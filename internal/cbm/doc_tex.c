/*
 * doc_tex.c — LaTeX / TeX documents in the graph (the extraction half;
 * src/pipeline/doc_links_tex.c resolves).
 *
 * Like AsciiDoc and PDF, LaTeX is read directly without a tree-sitter grammar.
 * Each sectioning command (\part, \chapter, \section, \subsection,
 * \subsubsection, \paragraph, \subparagraph, with optional `*` and `[short]`)
 * outside comments (`%`, `\iffalse..\fi`) and verbatim-like environments
 * becomes a Section definition; its text up to the next heading becomes its
 * docstring.
 *
 * References become CBMDocLink tokens:
 *   include    \input{x}, \input x, \include{x}, \import{d}{x}, \verbatiminput{x}
 *              -> raw is target path
 *   package    \usepackage[...]{a,b}, \RequirePackage[...]{a,b} -> local .sty only
 *   bib        \bibliography{a,b}, \addbibresource[...]{x} -> raw is target path
 *   listing    \lstinputlisting[...]{x}
 *              -> raw is "path\tfirstline\tlastline" (empty when omitted)
 *   ref        \ref{k}, \eqref{k}, \nameref{k}, \pageref{k}, \autoref{k},
 *              \vref{k}, \Vref{k}, \fref{k}, \cref{k1,k2}, \crefrange{a}{b},
 *              \hyperref[k]{...}, and 1-arg wrapper macros -> raw is key or "cmd\tkey"
 *   code_path, \texttt{x}, \verb|x| classified via cbm_doclink_md_classify_span
 *   code_name
 */
#include "doclink.h"

#include "cbm.h"
#include "foundation/arena.h"
#include "foundation/constants.h"
#include "foundation/str_util.h"
#include "helpers.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TX_LIT(s) (s), (int)(sizeof(s) - SKIP_ONE)

enum {
    TX_BODY_MAX = 500,      /* section docstring cap (matches Markdown/AsciiDoc) */
    TX_SPAN_MAX = 150,      /* code span cap (matches MD_SPAN_MAX) */
    TX_TITLE_MAX = 256,     /* section title cap */
    TX_FIELD_MAX = 512,     /* path / label / option cap */
    TX_WRAPPER_MAX = 64,    /* ref-wrapper macro name cap */
    TX_ENV_MAX = 32,        /* environment name cap */
    TX_OPT_INT_MAX = 16,    /* firstline/lastline decimal buffer */
    TX_HEADS_INIT = 16,     /* initial heading array capacity */
    TX_SB_INIT = 256,       /* initial scope buffer capacity */
    TX_MULTILINE_MAX = 6,   /* max lines for a multi-line title or wrapper body */
    TX_BRACE_LOOKAHEAD = 3, /* lines to look ahead for a wrapper body's '{' */
    TX_ASCII_CASE_DIFF = 32,
    TX_REF_SUBSTR_LEN = 3,
    TX_ONE_ARG_LEN = 3, /* "[1]" */
    TX_BLK_NONE = 0,
    TX_BLK_VERBATIM = 1,
    TX_BLK_COMMENT = 2,
};

typedef enum {
    TX_CMD_NONE = 0,
    TX_CMD_IGNORE,
    TX_CMD_VERB,
    TX_CMD_TEXTTT,
    TX_CMD_NEWCMD,
    TX_CMD_LABEL,
    TX_CMD_HYPERREF,
    TX_CMD_REF,
    TX_CMD_REF_LIST,
    TX_CMD_REF_RANGE,
    TX_CMD_INPUT,
    TX_CMD_INCLUDE,
    TX_CMD_IMPORT,
    TX_CMD_PACKAGE,
    TX_CMD_BIB,
    TX_CMD_LISTING,
} tx_cmd_kind_t;

typedef struct {
    const char *name;
    int len;
    tx_cmd_kind_t kind;
} tx_cmd_entry_t;

typedef struct {
    const char *s;
    int len;      /* raw line length without '\n' */
    int code_len; /* length before first unescaped '%' */
} tx_line_t;

typedef struct {
    int line; /* 0-based */
    const char *title;
    const char *qn;
    bool shared_qn;
} tx_head_t;

typedef struct {
    CBMArena *a;
    char *buf;
    size_t len;
    size_t cap;
    bool failed;
} tx_sb_t;

typedef struct {
    CBMExtractCtx *ctx;
    CBMArena *scratch;
    tx_line_t *L;
    int n;
    unsigned char *in_block; /* TX_BLK_VERBATIM or TX_BLK_COMMENT */
    tx_head_t *heads;
    int nheads;
    int head_cap;
    char *span_buf;
    tx_sb_t scope;
    bool has_scope;
    bool failed;
} tx_doc_t;

static void tx_sb_put(tx_sb_t *sb, const char *s, size_t n) {
    if (sb->failed || n == 0) {
        return;
    }
    if (sb->len + n + SKIP_ONE > sb->cap) {
        size_t ncap = sb->cap ? sb->cap * PAIR_LEN : TX_SB_INIT;
        while (ncap < sb->len + n + SKIP_ONE) {
            ncap *= PAIR_LEN;
        }
        char *nb = (char *)cbm_arena_alloc(sb->a, ncap);
        if (!nb) {
            sb->failed = true;
            return;
        }
        if (sb->len > 0) {
            memcpy(nb, sb->buf, sb->len);
        }
        sb->buf = nb;
        sb->cap = ncap;
    }
    memcpy(sb->buf + sb->len, s, n);
    sb->len += n;
    sb->buf[sb->len] = '\0';
}

static bool tx_blank(char c) {
    return c == ' ' || c == '\t' || c == '\r';
}

static bool tx_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool tx_digit(char c) {
    return c >= '0' && c <= '9';
}

static char tx_lower(char c) {
    if (c >= 'A' && c <= 'Z') {
        return (char)(c + TX_ASCII_CASE_DIFF);
    }
    return c;
}

static int tx_skip_blanks(const char *s, int len, int p) {
    while (p < len && tx_blank(s[p])) {
        p++;
    }
    return p;
}

static void tx_trim(const char *s, int *a, int *b) {
    while (*a < *b && tx_blank(s[*a])) {
        (*a)++;
    }
    while (*b > *a && tx_blank(s[*b - SKIP_ONE])) {
        (*b)--;
    }
}

static void tx_set_span(int *oa, int *ob, int a, int b) {
    if (oa) {
        *oa = a;
    }
    if (ob) {
        *ob = b;
    }
}

/* Length before the first unescaped '%' on a line (trailing whitespace kept
 * for multi-line joins; trimmed by callers where needed). */
static int tx_strip_comment(const char *s, int len) {
    int i = 0;
    while (i < len) {
        const char *pct = memchr(s + i, '%', (size_t)(len - i));
        if (!pct) {
            return len;
        }
        int idx = (int)(pct - s);
        int bs = 0;
        for (int k = idx - SKIP_ONE; k >= 0 && s[k] == '\\'; k--) {
            bs++;
        }
        if ((bs & SKIP_ONE) == 0) {
            return idx;
        }
        i = idx + SKIP_ONE;
    }
    return len;
}

static int tx_rlen(const char *s, int len) {
    while (len > 0 && tx_blank(s[len - SKIP_ONE])) {
        len--;
    }
    return len;
}

static bool tx_lines(tx_doc_t *d, const char *src, int len) {
    int count = SKIP_ONE;
    for (int i = 0; i < len; i++) {
        count += src[i] == '\n';
    }
    d->L = (tx_line_t *)cbm_arena_alloc(d->scratch, (size_t)count * sizeof(*d->L));
    d->in_block = (unsigned char *)cbm_arena_alloc(d->scratch, (size_t)count);
    if (!d->L || !d->in_block) {
        return false;
    }
    memset(d->in_block, 0, (size_t)count);
    int pos = 0;
    for (int i = 0; i < count; i++) {
        const char *nl = memchr(src + pos, '\n', (size_t)(len - pos));
        int end = nl ? (int)(nl - src) : len;
        int raw_len = end - pos;
        d->L[i] = (tx_line_t){
            .s = src + pos,
            .len = raw_len,
            .code_len = tx_strip_comment(src + pos, raw_len),
        };
        pos = end + SKIP_ONE;
    }
    d->n = count;
    return true;
}

/* Match `\begin{env}` or `\end{env}` anywhere on a line slice. */
static bool tx_env_tag(const char *s, int len, const char *kw, int kwl, char *env, size_t env_cap) {
    int i = 0;
    while (i + kwl + PAIR_LEN < len) {
        const char *bs = memchr(s + i, '\\', (size_t)(len - i));
        if (!bs) {
            return false;
        }
        i = (int)(bs - s);
        if (i + kwl + PAIR_LEN >= len) {
            return false;
        }
        if (memcmp(s + i + SKIP_ONE, kw, (size_t)kwl) == 0) {
            int k = tx_skip_blanks(s, len, i + SKIP_ONE + kwl);
            if (k < len && s[k] == '{') {
                int a = k + SKIP_ONE;
                const char *cl = memchr(s + a, '}', (size_t)(len - a));
                if (cl && cl > s + a && (size_t)(cl - (s + a)) < env_cap) {
                    size_t n = (size_t)(cl - (s + a));
                    memcpy(env, s + a, n);
                    env[n] = '\0';
                    return true;
                }
            }
        }
        i++;
    }
    return false;
}

static unsigned char tx_skip_env_kind(const char *env) {
    if (strcmp(env, "comment") == 0) {
        return TX_BLK_COMMENT;
    }
    if (strcmp(env, "verbatim") == 0 || strcmp(env, "verbatim*") == 0 ||
        strcmp(env, "lstlisting") == 0 || strcmp(env, "minted") == 0) {
        return TX_BLK_VERBATIM;
    }
    return TX_BLK_NONE;
}

/* Parse a balanced `[...]` group starting at s[pos] == '['. Returns index
 * right after `]`, or CBM_NOT_FOUND if unclosed on this line. */
static int tx_skip_brackets(const char *s, int len, int pos, int *oa, int *ob) {
    if (pos >= len || s[pos] != '[') {
        return CBM_NOT_FOUND;
    }
    int depth = SKIP_ONE;
    int brace = 0;
    for (int k = pos + SKIP_ONE; k < len; k++) {
        if (s[k] == '\\' && k + SKIP_ONE < len) {
            k++;
            continue;
        }
        if (s[k] == '{') {
            brace++;
        } else if (s[k] == '}' && brace > 0) {
            brace--;
        } else if (brace == 0 && s[k] == '[') {
            depth++;
        } else if (brace == 0 && s[k] == ']') {
            depth--;
            if (depth == 0) {
                tx_set_span(oa, ob, pos + SKIP_ONE, k);
                return k + SKIP_ONE;
            }
        }
    }
    return CBM_NOT_FOUND;
}

/* Parse a balanced `{...}` group starting at s[pos] == '{'. Returns index
 * right after `}`, or CBM_NOT_FOUND if unclosed on this line. */
static int tx_parse_braces(const char *s, int len, int pos, int *oa, int *ob) {
    if (pos >= len || s[pos] != '{') {
        return CBM_NOT_FOUND;
    }
    int depth = SKIP_ONE;
    for (int k = pos + SKIP_ONE; k < len; k++) {
        if (s[k] == '\\' && k + SKIP_ONE < len) {
            k++;
            continue;
        }
        if (s[k] == '{') {
            depth++;
        } else if (s[k] == '}') {
            depth--;
            if (depth == 0) {
                tx_set_span(oa, ob, pos + SKIP_ONE, k);
                return k + SKIP_ONE;
            }
        }
    }
    return CBM_NOT_FOUND;
}

static int tx_braced_arg(const char *s, int len, int p, int *oa, int *ob) {
    return tx_parse_braces(s, len, tx_skip_blanks(s, len, p), oa, ob);
}

static bool tx_is_escaped_title_char(char c) {
    return c == '{' || c == '}' || c == '%' || c == '_' || c == '&' || c == '#';
}

static void tx_title_putc(char *out, size_t cap, size_t *w, char c) {
    if (*w + SKIP_ONE < cap) {
        out[(*w)++] = c;
    }
}

static void tx_title_put_space(char *out, size_t cap, size_t *w) {
    if (*w > 0 && out[*w - SKIP_ONE] != ' ') {
        tx_title_putc(out, cap, w, ' ');
    }
}

static void tx_title_scan_line(const tx_line_t *line, int start_k, int *depth, char *out,
                               size_t cap, size_t *w) {
    const char *s = line->s;
    int len = line->code_len;
    for (int k = start_k; k < len && *depth > 0; k++) {
        char c = s[k];
        if (c == '\\' && k + SKIP_ONE < len && tx_is_escaped_title_char(s[k + SKIP_ONE])) {
            tx_title_putc(out, cap, w, s[++k]);
            continue;
        }
        if (c == '{') {
            (*depth)++;
        } else if (c == '}') {
            (*depth)--;
        } else if (tx_blank(c)) {
            tx_title_put_space(out, cap, w);
        } else {
            tx_title_putc(out, cap, w, c);
        }
    }
}

/* Read a `{...}` title that may span up to TX_MULTILINE_MAX lines, collapsing
 * whitespace into `out`. Returns true on balanced close. */
static bool tx_read_title(const tx_doc_t *d, int start_line, int pos, char *out, size_t cap) {
    if (pos >= d->L[start_line].code_len || d->L[start_line].s[pos] != '{') {
        return false;
    }
    int depth = SKIP_ONE;
    size_t w = 0;
    int k = pos + SKIP_ONE;
    for (int ln = start_line; ln < d->n && ln < start_line + TX_MULTILINE_MAX; ln++) {
        tx_title_scan_line(&d->L[ln], k, &depth, out, cap, &w);
        if (depth == 0) {
            break;
        }
        tx_title_put_space(out, cap, &w);
        k = 0;
    }
    if (depth != 0) {
        return false;
    }
    while (w > 0 && out[w - SKIP_ONE] == ' ') {
        w--;
    }
    out[w] = '\0';
    return w > 0;
}

static bool tx_is_section_cmd(const char *cmd, int len) {
    static const struct {
        const char *name;
        int len;
    } CMDS[] = {
        {TX_LIT("part")},         {TX_LIT("chapter")},       {TX_LIT("section")},
        {TX_LIT("subsection")},   {TX_LIT("subsubsection")}, {TX_LIT("paragraph")},
        {TX_LIT("subparagraph")},
    };
    for (size_t i = 0; i < sizeof(CMDS) / sizeof(CMDS[0]); i++) {
        if (CMDS[i].len == len && memcmp(cmd, CMDS[i].name, (size_t)len) == 0) {
            return true;
        }
    }
    return false;
}

static bool tx_heading(const tx_doc_t *d, int ln, char *title, size_t cap) {
    const char *s = d->L[ln].s;
    int len = d->L[ln].code_len;
    int k = tx_skip_blanks(s, len, 0);
    if (k >= len || s[k] != '\\') {
        return false;
    }
    int ca = k + SKIP_ONE;
    int cb = ca;
    while (cb < len && tx_alpha(s[cb])) {
        cb++;
    }
    if (!tx_is_section_cmd(s + ca, cb - ca)) {
        return false;
    }
    k = cb;
    if (k < len && s[k] == '*') {
        k++;
    }
    k = tx_skip_blanks(s, len, k);
    if (k < len && s[k] == '[') {
        k = tx_skip_brackets(s, len, k, NULL, NULL);
        if (k < 0) {
            return false;
        }
        k = tx_skip_blanks(s, len, k);
    }
    return tx_read_title(d, ln, k, title, cap);
}

static bool tx_is_if_open_cmd(const char *cmd, int len) {
    if (len < PAIR_LEN || cmd[0] != 'i' || cmd[SKIP_ONE] != 'f') {
        return false;
    }
    /* \iff is math "if and only if", not a TeX conditional. */
    return !(len == CBM_SZ_3 && cmd[PAIR_LEN] == 'f');
}

static bool tx_starts_iffalse(const char *s, int len, int *after) {
    int k = tx_skip_blanks(s, len, 0);
    if (k >= len || s[k] != '\\') {
        return false;
    }
    int ca = k + SKIP_ONE;
    int cb = ca;
    while (cb < len && tx_alpha(s[cb])) {
        cb++;
    }
    const size_t iflen = sizeof("iffalse") - SKIP_ONE;
    if ((size_t)(cb - ca) != iflen || memcmp(s + ca, "iffalse", iflen) != 0) {
        return false;
    }
    *after = cb;
    return true;
}

/* Update nested \iffalse..\fi depth on one line. Enters only when \iffalse
 * opens the line so `\let\if@foo\iffalse` in .sty files never triggers. */
static bool tx_iffalse_line(const tx_line_t *line, int *depth) {
    const char *s = line->s;
    int len = line->code_len;
    int k = 0;
    if (*depth == 0) {
        if (!tx_starts_iffalse(s, len, &k)) {
            return false;
        }
        *depth = SKIP_ONE;
    }
    while (k < len && *depth > 0) {
        const char *bs = memchr(s + k, '\\', (size_t)(len - k));
        if (!bs) {
            break;
        }
        int ca = (int)(bs - s) + SKIP_ONE;
        int cb = ca;
        while (cb < len && tx_alpha(s[cb])) {
            cb++;
        }
        int clen = cb - ca;
        if (clen == PAIR_LEN && s[ca] == 'f' && s[ca + SKIP_ONE] == 'i') {
            (*depth)--;
        } else if (tx_is_if_open_cmd(s + ca, clen)) {
            (*depth)++;
        }
        k = cb > ca ? cb : ca + SKIP_ONE;
    }
    return true;
}

static void tx_mark_blocks(tx_doc_t *d) {
    char open_env[TX_ENV_MAX] = {0};
    unsigned char open_kind = TX_BLK_NONE;
    int if_depth = 0;
    for (int i = 0; i < d->n; i++) {
        char env[TX_ENV_MAX];
        if (open_kind != TX_BLK_NONE) {
            d->in_block[i] = open_kind;
            if (tx_env_tag(d->L[i].s, d->L[i].len, TX_LIT("end"), env, sizeof(env)) &&
                strcmp(env, open_env) == 0) {
                open_kind = TX_BLK_NONE;
            }
            continue;
        }
        if (tx_iffalse_line(&d->L[i], &if_depth)) {
            d->in_block[i] = TX_BLK_COMMENT;
            continue;
        }
        if (!tx_env_tag(d->L[i].s, d->L[i].code_len, TX_LIT("begin"), env, sizeof(env))) {
            continue;
        }
        unsigned char kind = tx_skip_env_kind(env);
        if (kind == TX_BLK_NONE) {
            continue;
        }
        open_kind = kind;
        (void)snprintf(open_env, sizeof(open_env), "%s", env);
        d->in_block[i] = kind;
        /* single-line \begin{verbatim}...\end{verbatim} */
        if (tx_env_tag(d->L[i].s, d->L[i].code_len, TX_LIT("end"), env, sizeof(env)) &&
            strcmp(env, open_env) == 0) {
            open_kind = TX_BLK_NONE;
        }
    }
}

static bool tx_push_head(tx_doc_t *d, int line, const char *title) {
    if (d->nheads >= d->head_cap) {
        int ncap = d->head_cap ? d->head_cap * PAIR_LEN : TX_HEADS_INIT;
        tx_head_t *nh = (tx_head_t *)cbm_arena_alloc(d->scratch, (size_t)ncap * sizeof(*nh));
        if (!nh) {
            return false;
        }
        if (d->nheads > 0) {
            memcpy(nh, d->heads, (size_t)d->nheads * sizeof(*nh));
        }
        d->heads = nh;
        d->head_cap = ncap;
    }
    char *dup = cbm_arena_strdup(d->ctx->arena, title);
    if (!dup) {
        return false;
    }
    d->heads[d->nheads++] = (tx_head_t){.line = line, .title = dup};
    return true;
}

static void tx_collect_headings(tx_doc_t *d) {
    char title[TX_TITLE_MAX];
    for (int i = 0; i < d->n; i++) {
        if (d->in_block[i] || !tx_heading(d, i, title, sizeof(title))) {
            continue;
        }
        if (!tx_push_head(d, i, title)) {
            d->failed = true;
            return;
        }
    }
}

static const char *tx_qn_segment(CBMArena *a, const char *name) {
    char *out = cbm_arena_strdup(a, name);
    if (!out) {
        return NULL;
    }
    size_t w = 0;
    bool in_ws = false;
    for (const char *p = name; *p; p++) {
        if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
            in_ws = true;
            continue;
        }
        if (in_ws && w > 0) {
            out[w++] = '-';
        }
        in_ws = false;
        out[w++] = *p;
    }
    out[w] = '\0';
    return out;
}

static int tx_append_body_line(const tx_line_t *line, char *buf, int w) {
    const char *s = line->s;
    int len = line->code_len;
    for (int i = 0; i < len && w < TX_BODY_MAX; i++) {
        char c = s[i];
        if (tx_blank(c)) {
            if (w > 0 && buf[w - SKIP_ONE] != ' ') {
                buf[w++] = ' ';
            }
            continue;
        }
        buf[w++] = c;
    }
    if (w > 0 && w < TX_BODY_MAX && buf[w - SKIP_ONE] != ' ') {
        buf[w++] = ' ';
    }
    return w;
}

static const char *tx_body(const tx_doc_t *d, int from, int to) {
    char buf[TX_BODY_MAX + SKIP_ONE];
    int w = 0;
    for (int k = from; k < to && w < TX_BODY_MAX; k++) {
        if (d->in_block[k] != TX_BLK_COMMENT) {
            w = tx_append_body_line(&d->L[k], buf, w);
        }
    }
    buf[w] = '\0';
    w = cbm_utf8_trim_partial(buf);
    while (w > 0 && buf[w - SKIP_ONE] == ' ') {
        w--;
    }
    return w > 0 ? cbm_arena_strndup(d->ctx->arena, buf, (size_t)w) : NULL;
}

static int tx_head_qn_cmp(const void *a, const void *b) {
    const tx_head_t *x = *(const tx_head_t *const *)a;
    const tx_head_t *y = *(const tx_head_t *const *)b;
    return strcmp(x->qn, y->qn);
}

static void tx_mark_shared_qns(tx_doc_t *d) {
    if (d->nheads <= SKIP_ONE) {
        return;
    }
    tx_head_t **by = (tx_head_t **)cbm_arena_alloc(d->scratch, (size_t)d->nheads * sizeof(*by));
    if (!by) {
        d->failed = true;
        return;
    }
    for (int h = 0; h < d->nheads; h++) {
        by[h] = &d->heads[h];
    }
    qsort(by, (size_t)d->nheads, sizeof(*by), tx_head_qn_cmp);
    for (int h = SKIP_ONE; h < d->nheads; h++) {
        if (strcmp(by[h]->qn, by[h - SKIP_ONE]->qn) == 0) {
            by[h]->shared_qn = true;
            by[h - SKIP_ONE]->shared_qn = true;
        }
    }
}

static void tx_sections(tx_doc_t *d) {
    CBMExtractCtx *ctx = d->ctx;
    CBMArena *a = ctx->arena;
    for (int h = 0; h < d->nheads; h++) {
        const char *seg = tx_qn_segment(a, d->heads[h].title);
        d->heads[h].qn = seg ? cbm_fqn_compute(a, ctx->project, ctx->rel_path, seg) : NULL;
        if (!d->heads[h].qn) {
            d->failed = true;
            return;
        }
    }
    tx_mark_shared_qns(d);
    if (d->failed) {
        return;
    }
    for (int h = 0; h < d->nheads; h++) {
        const tx_head_t *hd = &d->heads[h];
        int end = h + SKIP_ONE < d->nheads ? d->heads[h + SKIP_ONE].line : d->n;
        int last = end - SKIP_ONE;
        while (last > hd->line && tx_rlen(d->L[last].s, d->L[last].len) == 0) {
            last--;
        }
        CBMDefinition def;
        memset(&def, 0, sizeof(def));
        def.name = hd->title;
        def.qualified_name = hd->qn;
        def.label = "Section";
        def.file_path = ctx->rel_path;
        def.start_line = (uint32_t)hd->line + SKIP_ONE;
        def.end_line = (uint32_t)last + SKIP_ONE;
        def.is_exported = true;
        def.docstring = tx_body(d, hd->line + SKIP_ONE, end);
        cbm_defs_push(&ctx->result->defs, a, def);
    }
}

static const tx_head_t *tx_enclosing_section(const tx_doc_t *d, int line) {
    int lo = 0;
    int hi = d->nheads;
    while (lo < hi) {
        int mid = lo + ((hi - lo) / PAIR_LEN);
        if (d->heads[mid].line <= line) {
            lo = mid + SKIP_ONE;
        } else {
            hi = mid;
        }
    }
    const tx_head_t *sec = lo > 0 ? &d->heads[lo - SKIP_ONE] : NULL;
    return (sec && !sec->shared_qn) ? sec : NULL;
}

static void tx_push(tx_doc_t *d, int line, int syntax, const char *raw) {
    if (!raw) {
        d->failed = true;
        return;
    }
    CBMExtractCtx *ctx = d->ctx;
    const tx_head_t *sec = tx_enclosing_section(d, line);
    const char *source_qn = "";
    if (sec) {
        source_qn = sec->qn;
    } else if (ctx->module_qn) {
        source_qn = ctx->module_qn;
    }
    CBMDocLink link = {
        .source_qn = source_qn,
        .raw = raw,
        .line = (uint32_t)line + SKIP_ONE,
        .def_line = sec ? (uint32_t)sec->line + SKIP_ONE : SKIP_ONE,
        .syntax = (uint16_t)syntax,
        .flags = sec ? 0 : CBM_DOCLINK_FLAG_FILE,
    };
    cbm_doclinks_push(&ctx->result->doc_links, ctx->arena, link);
}

static void tx_scope_ensure_header(tx_doc_t *d) {
    if (!d->has_scope) {
        tx_sb_put(&d->scope, CBM_DOCLINK_TEX_SCOPE_TAG "\n",
                  sizeof(CBM_DOCLINK_TEX_SCOPE_TAG "\n") - SKIP_ONE);
        d->has_scope = true;
    }
}

static bool tx_valid_target(const char *s, int len) {
    if (len <= 0 || len >= TX_FIELD_MAX) {
        return false;
    }
    for (int i = 0; i < len; i++) {
        char c = s[i];
        if (c == '\\' || c == '#' || c == '\t' || c == '\n' || c == '\r') {
            return false;
        }
    }
    return true;
}

static void tx_record_label(tx_doc_t *d, int line, const char *key, int klen) {
    if (!tx_valid_target(key, klen)) {
        return;
    }
    tx_scope_ensure_header(d);
    const tx_head_t *sec = tx_enclosing_section(d, line);
    const char *qn = sec ? sec->qn : "";
    tx_sb_put(&d->scope, "L\t", PAIR_LEN);
    tx_sb_put(&d->scope, key, (size_t)klen);
    tx_sb_put(&d->scope, "\t", SKIP_ONE);
    tx_sb_put(&d->scope, qn, strlen(qn));
    tx_sb_put(&d->scope, "\n", SKIP_ONE);
    if (d->scope.failed) {
        d->failed = true;
    }
}

static void tx_record_wrapper(tx_doc_t *d, const char *name, int nlen) {
    if (nlen <= 0 || nlen >= TX_WRAPPER_MAX) {
        return;
    }
    tx_scope_ensure_header(d);
    tx_sb_put(&d->scope, "W\t", PAIR_LEN);
    tx_sb_put(&d->scope, name, (size_t)nlen);
    tx_sb_put(&d->scope, "\n", SKIP_ONE);
    if (d->scope.failed) {
        d->failed = true;
    }
}

static bool tx_has_ref_substr(const char *cmd, int len) {
    for (int i = 0; i + TX_REF_SUBSTR_LEN <= len; i++) {
        if (tx_lower(cmd[i]) == 'r' && tx_lower(cmd[i + SKIP_ONE]) == 'e' &&
            tx_lower(cmd[i + PAIR_LEN]) == 'f') {
            return true;
        }
    }
    return false;
}

static bool tx_parse_wrapper_sig(const char *s, int len, int p, int *na, int *nb, int *out_p) {
    if (p < len && s[p] == '*') {
        p++;
    }
    p = tx_skip_blanks(s, len, p);
    bool braced = (p < len && s[p] == '{');
    if (braced) {
        p++;
    }
    if (p >= len || s[p] != '\\') {
        return false;
    }
    *na = p + SKIP_ONE;
    *nb = *na;
    while (*nb < len && tx_alpha(s[*nb])) {
        (*nb)++;
    }
    if (*nb == *na || !tx_has_ref_substr(s + *na, *nb - *na)) {
        return false;
    }
    p = *nb;
    if (braced) {
        if (p >= len || s[p] != '}') {
            return false;
        }
        p++;
    }
    p = tx_skip_blanks(s, len, p);
    if (p + TX_ONE_ARG_LEN > len || memcmp(s + p, "[1]", TX_ONE_ARG_LEN) != 0) {
        return false;
    }
    *out_p = p + TX_ONE_ARG_LEN;
    return true;
}

static bool tx_find_open_brace(const tx_doc_t *d, int start_line, int *ln, int *p) {
    int cur = start_line;
    int pos = *p;
    while (cur < d->n && cur < start_line + TX_BRACE_LOOKAHEAD) {
        const char *ls = d->L[cur].s;
        int llen = d->L[cur].code_len;
        pos = tx_skip_blanks(ls, llen, pos);
        if (pos < llen) {
            *ln = cur;
            *p = pos;
            return ls[pos] == '{';
        }
        cur++;
        pos = 0;
    }
    return false;
}

static void tx_scan_wrapper_body_line(const tx_line_t *line, int start_p, int *depth,
                                      bool *has_ref_cmd, bool *has_param1) {
    const char *ls = line->s;
    int llen = line->code_len;
    for (int p = start_p; p < llen && *depth > 0; p++) {
        if (ls[p] == '\\' && p + SKIP_ONE < llen) {
            int ca = p + SKIP_ONE;
            int cb = ca;
            while (cb < llen && tx_alpha(ls[cb])) {
                cb++;
            }
            if (cb > ca && tx_has_ref_substr(ls + ca, cb - ca)) {
                *has_ref_cmd = true;
            }
            p = cb > ca ? cb - SKIP_ONE : p + SKIP_ONE;
        } else if (ls[p] == '#' && p + SKIP_ONE < llen && ls[p + SKIP_ONE] == '1') {
            *has_param1 = true;
        } else if (ls[p] == '{') {
            (*depth)++;
        } else if (ls[p] == '}') {
            (*depth)--;
        }
    }
}

/* Scan `\newcommand{\foo}[1]{...}` or `\newcommand\foo[1]{...}` (body may span
 * lines); if the body invokes a ref command with `#1`, record `W\tfoo`. */
static void tx_scan_newcommand(tx_doc_t *d, int start_line, int p) {
    int na = 0;
    int nb = 0;
    if (!tx_parse_wrapper_sig(d->L[start_line].s, d->L[start_line].code_len, p, &na, &nb, &p)) {
        return;
    }
    int ln = start_line;
    if (!tx_find_open_brace(d, start_line, &ln, &p)) {
        return;
    }
    int depth = SKIP_ONE;
    bool has_ref_cmd = false;
    bool has_param1 = false;
    p++;
    for (; ln < d->n && ln < start_line + TX_MULTILINE_MAX && depth > 0; ln++) {
        tx_scan_wrapper_body_line(&d->L[ln], p, &depth, &has_ref_cmd, &has_param1);
        p = 0;
    }
    if (depth == 0 && has_ref_cmd && has_param1) {
        tx_record_wrapper(d, d->L[start_line].s + na, nb - na);
    }
}

/* Extract an integer option value (e.g. `firstline=12`) from `[opts]`. */
static void tx_opt_int(const char *opts, int len, const char *key, int kl, char *out, size_t cap) {
    out[0] = '\0';
    for (int i = 0; i + kl < len; i++) {
        if ((i > 0 && tx_alpha(opts[i - SKIP_ONE])) || memcmp(opts + i, key, (size_t)kl) != 0) {
            continue;
        }
        int k = tx_skip_blanks(opts, len, i + kl);
        if (k >= len || opts[k] != '=') {
            continue;
        }
        k = tx_skip_blanks(opts, len, k + SKIP_ONE);
        int a = k;
        while (k < len && tx_digit(opts[k])) {
            k++;
        }
        if (k > a && (size_t)(k - a) < cap) {
            memcpy(out, opts + a, (size_t)(k - a));
            out[k - a] = '\0';
            return;
        }
    }
}

static void tx_push_code_span(tx_doc_t *d, int ln, const char *s, int n) {
    CBMDocLinkMdPath p;
    if (n <= 0 || n > TX_SPAN_MAX) {
        return;
    }
    if (cbm_doclink_md_classify_span(s, (size_t)n, d->span_buf, TX_SPAN_MAX + SKIP_ONE, &p)) {
        int syntax = p.shape == CBM_DOCLINK_MD_QUALIFIED ? CBM_DOCLINK_TEX_CODE_NAME
                                                         : CBM_DOCLINK_TEX_CODE_PATH;
        tx_push(d, ln, syntax, cbm_arena_strndup(d->ctx->arena, s, (size_t)n));
    }
}

static void tx_push_item(tx_doc_t *d, int ln, int syntax, const char *s, int a, int b) {
    tx_trim(s, &a, &b);
    if (tx_valid_target(s + a, b - a)) {
        tx_push(d, ln, syntax, cbm_arena_strndup(d->ctx->arena, s + a, (size_t)(b - a)));
    }
}

static void tx_push_targets(tx_doc_t *d, int ln, int syntax, const char *s, int a, int b,
                            bool split_comma) {
    if (!split_comma) {
        tx_push_item(d, ln, syntax, s, a, b);
        return;
    }
    int item = a;
    while (item <= b) {
        const char *comma = memchr(s + item, ',', (size_t)(b - item));
        int end = comma ? (int)(comma - s) : b;
        tx_push_item(d, ln, syntax, s, item, end);
        item = end + SKIP_ONE;
    }
}

static tx_cmd_kind_t tx_lookup_cmd(const char *cmd, int len) {
    static const tx_cmd_entry_t TABLE[] = {
        {TX_LIT("verb"), TX_CMD_VERB},
        {TX_LIT("texttt"), TX_CMD_TEXTTT},
        {TX_LIT("newcommand"), TX_CMD_NEWCMD},
        {TX_LIT("renewcommand"), TX_CMD_NEWCMD},
        {TX_LIT("providecommand"), TX_CMD_NEWCMD},
        {TX_LIT("label"), TX_CMD_LABEL},
        {TX_LIT("zlabel"), TX_CMD_LABEL},
        {TX_LIT("hyperref"), TX_CMD_HYPERREF},
        {TX_LIT("ref"), TX_CMD_REF},
        {TX_LIT("eqref"), TX_CMD_REF},
        {TX_LIT("pageref"), TX_CMD_REF},
        {TX_LIT("autoref"), TX_CMD_REF},
        {TX_LIT("autopageref"), TX_CMD_REF},
        {TX_LIT("nameref"), TX_CMD_REF},
        {TX_LIT("vref"), TX_CMD_REF},
        {TX_LIT("Vref"), TX_CMD_REF},
        {TX_LIT("fref"), TX_CMD_REF},
        {TX_LIT("footref"), TX_CMD_REF},
        {TX_LIT("subref"), TX_CMD_REF},
        {TX_LIT("cref"), TX_CMD_REF_LIST},
        {TX_LIT("Cref"), TX_CMD_REF_LIST},
        {TX_LIT("cpageref"), TX_CMD_REF_LIST},
        {TX_LIT("Cpageref"), TX_CMD_REF_LIST},
        {TX_LIT("zcref"), TX_CMD_REF_LIST},
        {TX_LIT("zcpageref"), TX_CMD_REF_LIST},
        {TX_LIT("namecref"), TX_CMD_REF_LIST},
        {TX_LIT("nameCref"), TX_CMD_REF_LIST},
        {TX_LIT("lcnamecref"), TX_CMD_REF_LIST},
        {TX_LIT("namecrefs"), TX_CMD_REF_LIST},
        {TX_LIT("nameCrefs"), TX_CMD_REF_LIST},
        {TX_LIT("lcnamecrefs"), TX_CMD_REF_LIST},
        {TX_LIT("labelcref"), TX_CMD_REF_LIST},
        {TX_LIT("labelcpageref"), TX_CMD_REF_LIST},
        {TX_LIT("crefrange"), TX_CMD_REF_RANGE},
        {TX_LIT("Crefrange"), TX_CMD_REF_RANGE},
        {TX_LIT("vrefrange"), TX_CMD_REF_RANGE},
        {TX_LIT("vpagerefrange"), TX_CMD_REF_RANGE},
        {TX_LIT("input"), TX_CMD_INPUT},
        {TX_LIT("include"), TX_CMD_INCLUDE},
        {TX_LIT("verbatiminput"), TX_CMD_INCLUDE},
        {TX_LIT("VerbatimInput"), TX_CMD_INCLUDE},
        {TX_LIT("import"), TX_CMD_IMPORT},
        {TX_LIT("subimport"), TX_CMD_IMPORT},
        {TX_LIT("inputfrom"), TX_CMD_IMPORT},
        {TX_LIT("subinputfrom"), TX_CMD_IMPORT},
        {TX_LIT("includefrom"), TX_CMD_IMPORT},
        {TX_LIT("subincludefrom"), TX_CMD_IMPORT},
        {TX_LIT("usepackage"), TX_CMD_PACKAGE},
        {TX_LIT("RequirePackage"), TX_CMD_PACKAGE},
        {TX_LIT("bibliography"), TX_CMD_BIB},
        {TX_LIT("addbibresource"), TX_CMD_BIB},
        {TX_LIT("lstinputlisting"), TX_CMD_LISTING},
        {TX_LIT("href"), TX_CMD_IGNORE},
        {TX_LIT("refstepcounter"), TX_CMD_IGNORE},
    };
    for (size_t i = 0; i < sizeof(TABLE) / sizeof(TABLE[0]); i++) {
        if (TABLE[i].len == len && memcmp(cmd, TABLE[i].name, (size_t)len) == 0) {
            return TABLE[i].kind;
        }
    }
    return TX_CMD_NONE;
}

static int tx_handle_verb(tx_doc_t *d, int ln, int p, int fallback) {
    const char *s = d->L[ln].s;
    int len = d->L[ln].code_len;
    if (p < len && s[p] == '*') {
        p++;
    }
    if (p >= len || tx_alpha(s[p]) || tx_blank(s[p])) {
        return fallback;
    }
    char delim = s[p++];
    const char *end = memchr(s + p, delim, (size_t)(len - p));
    if (!end) {
        return fallback;
    }
    tx_push_code_span(d, ln, s + p, (int)(end - (s + p)));
    return (int)(end - s) + SKIP_ONE;
}

static int tx_handle_braced_targets(tx_doc_t *d, int ln, int p, int fallback, int syntax,
                                    bool allow_star, bool allow_opt, bool split_comma) {
    const char *s = d->L[ln].s;
    int len = d->L[ln].code_len;
    if (allow_star && p < len && s[p] == '*') {
        p++;
    }
    p = tx_skip_blanks(s, len, p);
    if (allow_opt && p < len && s[p] == '[') {
        p = tx_skip_brackets(s, len, p, NULL, NULL);
        if (p < 0) {
            return fallback;
        }
    }
    int a = 0;
    int b = 0;
    int next = tx_braced_arg(s, len, p, &a, &b);
    if (next < 0) {
        return fallback;
    }
    tx_push_targets(d, ln, syntax, s, a, b, split_comma);
    return next;
}

static int tx_handle_label(tx_doc_t *d, int ln, int p, int fallback) {
    const char *s = d->L[ln].s;
    int len = d->L[ln].code_len;
    p = tx_skip_blanks(s, len, p);
    /* cleveref optional type argument: \label[lemma]{lem:foo} */
    if (p < len && s[p] == '[') {
        p = tx_skip_brackets(s, len, p, NULL, NULL);
        if (p < 0) {
            return fallback;
        }
    }
    int a = 0;
    int b = 0;
    int next = tx_braced_arg(s, len, p, &a, &b);
    if (next < 0) {
        return fallback;
    }
    tx_trim(s, &a, &b);
    tx_record_label(d, ln, s + a, b - a);
    return next;
}

static int tx_handle_ref_range(tx_doc_t *d, int ln, int p, int fallback) {
    const char *s = d->L[ln].s;
    int len = d->L[ln].code_len;
    if (p < len && s[p] == '*') {
        p++;
    }
    int a1 = 0;
    int b1 = 0;
    int p2 = tx_braced_arg(s, len, p, &a1, &b1);
    if (p2 < 0) {
        return fallback;
    }
    tx_push_item(d, ln, CBM_DOCLINK_TEX_REF, s, a1, b1);
    int a2 = 0;
    int b2 = 0;
    int next = tx_braced_arg(s, len, p2, &a2, &b2);
    if (next < 0) {
        return p2;
    }
    tx_push_item(d, ln, CBM_DOCLINK_TEX_REF, s, a2, b2);
    return next;
}

static bool tx_bare_path_char(char c) {
    return !tx_blank(c) && c != '{' && c != '}' && c != '\\' && c != '[' && c != ']';
}

static int tx_handle_input(tx_doc_t *d, int ln, int p, int fallback) {
    const char *s = d->L[ln].s;
    int len = d->L[ln].code_len;
    int sp = tx_skip_blanks(s, len, p);
    if (sp < len && s[sp] == '{') {
        return tx_handle_braced_targets(d, ln, sp, fallback, CBM_DOCLINK_TEX_INCLUDE, false, false,
                                        false);
    }
    /* Classic TeX space form: `\input filename` */
    if (sp == p || sp >= len || !tx_bare_path_char(s[sp])) {
        return fallback;
    }
    int end = sp;
    while (end < len && tx_bare_path_char(s[end])) {
        end++;
    }
    tx_push_item(d, ln, CBM_DOCLINK_TEX_INCLUDE, s, sp, end);
    return end;
}

static int tx_handle_import(tx_doc_t *d, int ln, int p, int fallback) {
    const char *s = d->L[ln].s;
    int len = d->L[ln].code_len;
    int da = 0;
    int db = 0;
    int p2 = tx_braced_arg(s, len, p, &da, &db);
    if (p2 < 0) {
        return fallback;
    }
    int fa = 0;
    int fb = 0;
    int next = tx_braced_arg(s, len, p2, &fa, &fb);
    if (next < 0) {
        return fallback;
    }
    tx_trim(s, &da, &db);
    tx_trim(s, &fa, &fb);
    if (!tx_valid_target(s + fa, fb - fa)) {
        return next;
    }
    if (db == da) {
        tx_push(d, ln, CBM_DOCLINK_TEX_INCLUDE,
                cbm_arena_strndup(d->ctx->arena, s + fa, (size_t)(fb - fa)));
        return next;
    }
    if (tx_valid_target(s + da, db - da)) {
        const char *sep = s[db - SKIP_ONE] == '/' ? "" : "/";
        tx_push(
            d, ln, CBM_DOCLINK_TEX_INCLUDE,
            cbm_arena_sprintf(d->ctx->arena, "%.*s%s%.*s", db - da, s + da, sep, fb - fa, s + fa));
    }
    return next;
}

static int tx_handle_listing(tx_doc_t *d, int ln, int p, int fallback) {
    const char *s = d->L[ln].s;
    int len = d->L[ln].code_len;
    p = tx_skip_blanks(s, len, p);
    int oa = 0;
    int ob = 0;
    if (p < len && s[p] == '[') {
        p = tx_skip_brackets(s, len, p, &oa, &ob);
        if (p < 0) {
            return fallback;
        }
    }
    int a = 0;
    int b = 0;
    int next = tx_braced_arg(s, len, p, &a, &b);
    if (next < 0) {
        return fallback;
    }
    tx_trim(s, &a, &b);
    if (tx_valid_target(s + a, b - a)) {
        char first[TX_OPT_INT_MAX] = {0};
        char last[TX_OPT_INT_MAX] = {0};
        if (ob > oa) {
            tx_opt_int(s + oa, ob - oa, TX_LIT("firstline"), first, sizeof(first));
            tx_opt_int(s + oa, ob - oa, TX_LIT("lastline"), last, sizeof(last));
        }
        tx_push(d, ln, CBM_DOCLINK_TEX_LISTING,
                cbm_arena_sprintf(d->ctx->arena, "%.*s\t%s\t%s", b - a, s + a, first, last));
    }
    return next;
}

static int tx_handle_wrapper_call(tx_doc_t *d, int ln, const char *cmd, int clen, int p,
                                  int fallback) {
    if (clen >= TX_WRAPPER_MAX) {
        return fallback;
    }
    const char *s = d->L[ln].s;
    int len = d->L[ln].code_len;
    int a = 0;
    int b = 0;
    int next = tx_braced_arg(s, len, p, &a, &b);
    if (next < 0) {
        return fallback;
    }
    tx_trim(s, &a, &b);
    if (tx_valid_target(s + a, b - a)) {
        tx_push(d, ln, CBM_DOCLINK_TEX_REF,
                cbm_arena_sprintf(d->ctx->arena, "%.*s\t%.*s", clen, cmd, b - a, s + a));
    }
    return next;
}

static int tx_dispatch_cmd(tx_doc_t *d, int ln, const char *cmd, int clen, int cb) {
    const char *s = d->L[ln].s;
    int len = d->L[ln].code_len;
    int a = 0;
    int b = 0;
    int next = CBM_NOT_FOUND;
    switch (tx_lookup_cmd(cmd, clen)) {
    case TX_CMD_IGNORE:
        return cb;
    case TX_CMD_VERB:
        return tx_handle_verb(d, ln, cb, cb);
    case TX_CMD_TEXTTT:
        next = tx_braced_arg(s, len, cb, &a, &b);
        if (next > 0) {
            tx_trim(s, &a, &b);
            tx_push_code_span(d, ln, s + a, b - a);
            return next;
        }
        return cb;
    case TX_CMD_NEWCMD:
        tx_scan_newcommand(d, ln, cb);
        return cb;
    case TX_CMD_LABEL:
        return tx_handle_label(d, ln, cb, cb);
    case TX_CMD_HYPERREF:
        next = tx_skip_brackets(s, len, tx_skip_blanks(s, len, cb), &a, &b);
        if (next > 0) {
            tx_push_item(d, ln, CBM_DOCLINK_TEX_REF, s, a, b);
            return next;
        }
        return cb;
    case TX_CMD_REF:
        return tx_handle_braced_targets(d, ln, cb, cb, CBM_DOCLINK_TEX_REF, true, false, false);
    case TX_CMD_REF_LIST:
        return tx_handle_braced_targets(d, ln, cb, cb, CBM_DOCLINK_TEX_REF, true, false, true);
    case TX_CMD_REF_RANGE:
        return tx_handle_ref_range(d, ln, cb, cb);
    case TX_CMD_INPUT:
        return tx_handle_input(d, ln, cb, cb);
    case TX_CMD_INCLUDE:
        return tx_handle_braced_targets(d, ln, cb, cb, CBM_DOCLINK_TEX_INCLUDE, false, false,
                                        false);
    case TX_CMD_IMPORT:
        return tx_handle_import(d, ln, cb, cb);
    case TX_CMD_PACKAGE:
        return tx_handle_braced_targets(d, ln, cb, cb, CBM_DOCLINK_TEX_PACKAGE, false, true, true);
    case TX_CMD_BIB:
        return tx_handle_braced_targets(d, ln, cb, cb, CBM_DOCLINK_TEX_BIB, false, true, true);
    case TX_CMD_LISTING:
        return tx_handle_listing(d, ln, cb, cb);
    case TX_CMD_NONE:
        /* Candidate custom ref wrapper (\refsee{k}, \secref{k}, ...):
         * encoded as "cmd\tk" and resolved only if cmd was defined as a ref wrapper. */
        if (tx_has_ref_substr(cmd, clen)) {
            return tx_handle_wrapper_call(d, ln, cmd, clen, cb, cb);
        }
        return cb;
    }
    return cb;
}

static void tx_scan_line(tx_doc_t *d, int ln) {
    const char *s = d->L[ln].s;
    int len = d->L[ln].code_len;
    int k = 0;
    while (k < len && !d->failed) {
        const char *bs = memchr(s + k, '\\', (size_t)(len - k));
        if (!bs) {
            break;
        }
        k = (int)(bs - s);
        int ca = k + SKIP_ONE;
        int cb = ca;
        while (cb < len && tx_alpha(s[cb])) {
            cb++;
        }
        if (cb == ca) {
            k += (k + SKIP_ONE < len) ? PAIR_LEN : SKIP_ONE;
            continue;
        }
        k = tx_dispatch_cmd(d, ln, s + ca, cb - ca, cb);
    }
}

void cbm_tex_extract_document(CBMExtractCtx *ctx) {
    if (!ctx || !ctx->result || !ctx->source || ctx->source_len <= 0) {
        return;
    }
    CBMArena *scratch = ctx->scratch ? ctx->scratch : ctx->arena;
    tx_doc_t d = {
        .ctx = ctx,
        .scratch = scratch,
        .scope = {.a = scratch},
    };
    d.span_buf = (char *)cbm_arena_alloc(d.scratch, (size_t)TX_SPAN_MAX + SKIP_ONE);
    if (!d.span_buf || !tx_lines(&d, ctx->source, ctx->source_len)) {
        ctx->result->doc_links.failed = true;
        return;
    }
    tx_mark_blocks(&d);
    tx_collect_headings(&d);
    if (!d.failed) {
        tx_sections(&d);
    }
    if (!d.failed) {
        for (int i = 0; i < d.n && !d.failed; i++) {
            if (!d.in_block[i]) {
                tx_scan_line(&d, i);
            }
        }
    }
    if (!d.failed && d.has_scope) {
        ctx->result->doc_scope = cbm_arena_strndup(ctx->arena, d.scope.buf, d.scope.len);
        if (!ctx->result->doc_scope) {
            d.failed = true;
        }
    }
    if (d.failed) {
        ctx->result->doc_links.failed = true;
    }
}
