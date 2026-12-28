/*
 * test_doc_links_tex.c — LaTeX / TeX documents -> Sections and MENTIONS edges
 * (doc_tex.c, doc_links_tex.c).
 */
#include "../src/foundation/compat.h"
#include "test_doc_mentions_helpers.h"
#include "test_framework.h"
#include "test_helpers.h"

#include "cbm.h"
#include "doclink.h"
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const TEX_DOC =
    "\\documentclass{article}\n"                                     /* 1 */
    "\\newcommand\\refsee[1] % wrapper\n"                            /* 2 */
    "{\\nameref{#1} (str. \\pageref{#1})}\n"                         /* 3 */
    "\\addbibresource{refs.bib}\n"                                   /* 4 */
    "\\begin{document}\n"                                            /* 5 */
    "\\section{Introduction}\\label{sec:intro}\n"                    /* 6 */
    "Intro text with \\texttt{src/calc.c} and \\verb|src/calc.c|.\n" /* 7 */
    "See \\nameref{sec:ch1} and \\hyperref[sec:impl]{details}.\n"    /* 8 */
    "% \\section{Commented Out}\n"                                   /* 9 */
    "% \\input{chapters/hidden}\n"                                   /* 10 */
    "\\begin{verbatim}\n"                                            /* 11 */
    "\\section{Inside Verbatim}\n"                                   /* 12 */
    "\\input{chapters/verbatim_fake}\n"                              /* 13 */
    "\\end{verbatim}\n"                                              /* 14 */
    "\\subsection*[Short]{Implementation\n"                          /* 15 */
    "Details}\\label{sec:impl}\n"                                    /* 16 */
    "\\input{chapters/ch1}\n"                                        /* 17 */
    "\\newcommand{\\myinc}[1]{\\input{#1}}\n"                        /* 18 */
    "\\lstinputlisting[firstline=2,lastline=4]{src/calc.c}\n"        /* 19 */
    "\\bibliography{refs,missing_bib}\n"                             /* 20 */
    "\\end{document}\n";                                             /* 21 */

static const CBMDefinition *tex_def(const CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && strcmp(d->label, "Section") == 0 && d->name && strcmp(d->name, name) == 0) {
            return d;
        }
    }
    return NULL;
}

static bool tex_raw_has(const CBMFileResult *r, const char *needle) {
    for (int i = 0; i < r->doc_links.count; i++) {
        if (strstr(r->doc_links.items[i].raw, needle)) {
            return true;
        }
    }
    return false;
}

TEST(tex_scan_structure) {
    CBMFileResult *r = dm_extract(TEX_DOC, CBM_LANG_LATEX, "paper/main.tex");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->doc_links.failed);

    const CBMDefinition *intro = tex_def(r, "Introduction");
    const CBMDefinition *impl = tex_def(r, "Implementation Details");
    ASSERT_NOT_NULL(intro);
    ASSERT_NOT_NULL(impl);
    ASSERT_NULL(tex_def(r, "Commented Out"));
    ASSERT_NULL(tex_def(r, "Inside Verbatim"));
    ASSERT_EQ(intro->start_line, 6);
    ASSERT_EQ(intro->end_line, 14);
    ASSERT_EQ(impl->start_line, 15);
    ASSERT_STR_EQ(impl->qualified_name, "p.paper.main.Implementation-Details");

    /* labels & ref wrapper recorded in doc_scope */
    ASSERT_NOT_NULL(r->doc_scope);
    ASSERT_TRUE(strstr(r->doc_scope, "W\trefsee\n") != NULL);
    ASSERT_TRUE(strstr(r->doc_scope, "L\tsec:intro\tp.paper.main.Introduction\n") != NULL);
    ASSERT_TRUE(strstr(r->doc_scope, "L\tsec:impl\tp.paper.main.Implementation-Details\n") != NULL);

    /* includes, refs, bibliography, listings, inline code */
    const CBMDocLink *inc = dm_find_token(r, "chapters/ch1");
    ASSERT_NOT_NULL(inc);
    ASSERT_EQ(inc->syntax, CBM_DOCLINK_TEX_INCLUDE);
    ASSERT_EQ(inc->line, 17);
    ASSERT_STR_EQ(inc->source_qn, impl->qualified_name);

    const CBMDocLink *ref1 = dm_find_token(r, "sec:ch1");
    ASSERT_NOT_NULL(ref1);
    ASSERT_EQ(ref1->syntax, CBM_DOCLINK_TEX_REF);
    ASSERT_EQ(ref1->line, 8);
    ASSERT_NOT_NULL(dm_find_token(r, "sec:impl"));

    const CBMDocLink *bib1 = dm_find_token(r, "refs.bib");
    ASSERT_NOT_NULL(bib1);
    ASSERT_EQ(bib1->syntax, CBM_DOCLINK_TEX_BIB);
    ASSERT_NOT_NULL(dm_find_token(r, "refs"));
    ASSERT_NOT_NULL(dm_find_token(r, "missing_bib"));

    const CBMDocLink *lst = dm_find_token(r, "src/calc.c\t2\t4");
    ASSERT_NOT_NULL(lst);
    ASSERT_EQ(lst->syntax, CBM_DOCLINK_TEX_LISTING);
    ASSERT_EQ(lst->line, 19);

    const CBMDocLink *span = dm_find_token(r, "src/calc.c");
    ASSERT_NOT_NULL(span);
    ASSERT_EQ(span->syntax, CBM_DOCLINK_TEX_CODE_PATH);

    ASSERT_FALSE(tex_raw_has(r, "hidden"));
    ASSERT_FALSE(tex_raw_has(r, "verbatim_fake"));
    ASSERT_FALSE(tex_raw_has(r, "#1"));

    cbm_free_result(r);
    PASS();
}

static bool tex_edge(const char *db, const char *src, const char *tgt, const char *needle) {
    char props[512];
    int n = 0;
    dm_edge(db, src, tgt, props, sizeof(props), &n);
    return n == 1 && (!needle || strstr(props, needle));
}

static void tex_write_repo(const char *repo) {
    th_write_file(TH_PATH(repo, "main.tex"), TEX_DOC);
    th_write_file(TH_PATH(repo, "chapters/ch1.tex"),
                  "\\section{Chapter One}\\label{sec:ch1}\n"
                  "Back to \\cref{sec:intro} and \\refsee{sec:impl}.\n");
    th_write_file(TH_PATH(repo, "refs.bib"), "@article{knuth84, title={Literate Programming}}\n");
    th_write_file(TH_PATH(repo, "src/calc.c"), "/* calc */\n"
                                               "int calc_add(int a, int b) {\n"
                                               "    return a + b;\n"
                                               "}\n");
}

TEST(tex_resolve_pipeline) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_dltex_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char repo[512];
    char db[512];
    snprintf(repo, sizeof(repo), "%s/repo", tmp);
    snprintf(db, sizeof(db), "%s/g.db", tmp);

    tex_write_repo(repo);

    ASSERT_EQ(dm_index(repo, db, NULL), 0);

    /* \input{chapters/ch1} resolves to chapters/ch1.tex */
    ASSERT_TRUE(tex_edge(db, "main.Implementation-Details", "chapters.ch1.tex.__file__",
                         "\"via\":\"latex\",\"syntax\":\"include\",\"tier\":\"exact\""));
    /* \bibliography{refs} resolves to refs.bib */
    ASSERT_TRUE(
        tex_edge(db, "main.Implementation-Details", "refs.bib.__file__", "\"syntax\":\"bib\""));
    /* \lstinputlisting[firstline=2,lastline=4]{src/calc.c} binds calc_add */
    ASSERT_TRUE(
        tex_edge(db, "main.Implementation-Details", "src.calc.calc_add", "\"syntax\":\"listing\""));
    ASSERT_TRUE(
        tex_edge(db, "main.Implementation-Details", "src.calc.calc_add", "\"target_lines\":[2,4]"));
    /* \texttt{src/calc.c} resolves via Markdown code-span rules */
    ASSERT_TRUE(
        tex_edge(db, "main.Introduction", "src.calc.c.__file__", "\"syntax\":\"code_path\""));
    /* \nameref{sec:ch1} & \hyperref[sec:impl] & \cref{sec:intro,sec:impl} */
    ASSERT_TRUE(tex_edge(db, "main.Introduction", "chapters.ch1.Chapter-One",
                         "\"via\":\"latex\",\"syntax\":\"ref\",\"tier\":\"exact\""));
    ASSERT_TRUE(
        tex_edge(db, "main.Introduction", "main.Implementation-Details", "\"syntax\":\"ref\""));
    ASSERT_TRUE(
        tex_edge(db, "chapters.ch1.Chapter-One", "main.Introduction", "\"syntax\":\"ref\""));
    ASSERT_TRUE(tex_edge(db, "chapters.ch1.Chapter-One", "main.Implementation-Details",
                         "\"syntax\":\"ref\""));

    th_cleanup(tmp);
    PASS();
}

TEST(tex_links_incremental) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_dltex_inc_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char repo[512];
    char db[512];
    char full_db[512];
    snprintf(repo, sizeof(repo), "%s/repo", tmp);
    snprintf(db, sizeof(db), "%s/inc.db", tmp);
    snprintf(full_db, sizeof(full_db), "%s/full.db", tmp);

    tex_write_repo(repo);
    ASSERT_EQ(dm_index(repo, db, NULL), 0);

    /* Prose edit in a file with a \label keeps the same scope -> CLOSURE_REPAIR. */
    th_write_file(TH_PATH(repo, "chapters/ch1.tex"),
                  "\\section{Chapter One}\\label{sec:ch1}\n"
                  "Updated prose pointing to \\cref{sec:intro} and \\refsee{sec:impl}.\n");
    ASSERT_EQ(dm_step(repo, db, full_db, "prose edit", CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR), 0);

    /* Shifting calc_add below lines 2..4 keeps C scope identical -> CLOSURE_REPAIR. */
    th_write_file(TH_PATH(repo, "src/calc.c"), "/* calc */\n"
                                               "/* pad 1 */\n"
                                               "/* pad 2 */\n"
                                               "/* pad 3 */\n"
                                               "int calc_add(int a, int b) {\n"
                                               "    return a + b;\n"
                                               "}\n");
    ASSERT_EQ(dm_step(repo, db, full_db, "listing shifted", CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR),
              0);
    ASSERT_TRUE(tex_edge(db, "main.Implementation-Details", "src.calc.c.__file__",
                         "\"syntax\":\"listing\""));

    /* Adding a new \label changes the scope -> FORCED_FULL. */
    th_write_file(TH_PATH(repo, "chapters/ch1.tex"),
                  "\\section{Chapter One}\\label{sec:ch1}\n"
                  "\\subsection{Extra}\\label{sec:extra}\n"
                  "Back to \\cref{sec:intro} and \\refsee{sec:impl}.\n");
    ASSERT_EQ(dm_step(repo, db, full_db, "new label", CBM_INCREMENTAL_ROUTE_FORCED_FULL), 0);

    th_cleanup(tmp);
    PASS();
}

TEST(tex_extended_syntax) {
    static const char *const EXT_DOC =
        "\\documentclass{article}\n"
        "\\usepackage[utf8]{amsmath,localpkg}\n"
        "\\let\\iffoo\\iffalse\n"
        "\\begin{document}\n"
        "\\section{Alpha}\\label[section]{sec:alpha}\n"
        "\\iffalse\n"
        "\\section{Dead Section}\n"
        "\\iftrue\n"
        "\\input{chapters/dead}\n"
        "\\fi\n"
        "\\fii\n"
        "\\fi\n"
        "\\subparagraph{Leaf}\\label{sec:leaf}\n"
        "Range \\crefrange{sec:alpha}{sec:leaf} and \\Vref{sec:leaf}.\n"
        "\\input chapters/bare\n"
        "\\import{chapters}{imported}\n"
        "\\verbatiminput{snippet.py}\n"
        "\\end{document}\n";

    CBMFileResult *r = dm_extract(EXT_DOC, CBM_LANG_LATEX, "main.tex");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->doc_links.failed);

    ASSERT_NOT_NULL(tex_def(r, "Alpha"));
    ASSERT_NOT_NULL(tex_def(r, "Leaf"));
    ASSERT_NULL(tex_def(r, "Dead Section"));
    ASSERT_FALSE(tex_raw_has(r, "dead"));

    ASSERT_NOT_NULL(r->doc_scope);
    ASSERT_TRUE(strstr(r->doc_scope, "L\tsec:alpha\tp.main.Alpha\n") != NULL);
    ASSERT_TRUE(strstr(r->doc_scope, "L\tsec:leaf\tp.main.Leaf\n") != NULL);

    ASSERT_EQ(dm_find_token(r, "amsmath")->syntax, CBM_DOCLINK_TEX_PACKAGE);
    ASSERT_EQ(dm_find_token(r, "localpkg")->syntax, CBM_DOCLINK_TEX_PACKAGE);
    ASSERT_EQ(dm_find_token(r, "sec:alpha")->syntax, CBM_DOCLINK_TEX_REF);
    ASSERT_EQ(dm_find_token(r, "sec:leaf")->syntax, CBM_DOCLINK_TEX_REF);
    ASSERT_EQ(dm_find_token(r, "chapters/bare")->syntax, CBM_DOCLINK_TEX_INCLUDE);
    ASSERT_EQ(dm_find_token(r, "chapters/imported")->syntax, CBM_DOCLINK_TEX_INCLUDE);
    ASSERT_EQ(dm_find_token(r, "snippet.py")->syntax, CBM_DOCLINK_TEX_INCLUDE);
    cbm_free_result(r);

    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_dltex_ext_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char repo[512];
    char db[512];
    snprintf(repo, sizeof(repo), "%s/repo", tmp);
    snprintf(db, sizeof(db), "%s/g.db", tmp);

    th_write_file(TH_PATH(repo, "main.tex"), EXT_DOC);
    th_write_file(TH_PATH(repo, "localpkg.sty"), "\\ProvidesPackage{localpkg}\n");
    th_write_file(TH_PATH(repo, "chapters/bare.tex"), "\\section{Bare}\n");
    th_write_file(TH_PATH(repo, "chapters/imported.tex"), "\\section{Imported}\n");
    th_write_file(TH_PATH(repo, "snippet.py"), "x = 1\n");

    ASSERT_EQ(dm_index(repo, db, NULL), 0);

    ASSERT_TRUE(tex_edge(db, "main.tex.__file__", "localpkg.sty.__file__",
                         "\"via\":\"latex\",\"syntax\":\"package\",\"tier\":\"exact\""));
    ASSERT_TRUE(tex_edge(db, "main.Leaf", "main.Alpha", "\"syntax\":\"ref\""));
    ASSERT_TRUE(tex_edge(db, "main.Leaf", "chapters.bare.tex.__file__", "\"syntax\":\"include\""));
    ASSERT_TRUE(
        tex_edge(db, "main.Leaf", "chapters.imported.tex.__file__", "\"syntax\":\"include\""));
    ASSERT_TRUE(tex_edge(db, "main.Leaf", "snippet.py.__file__", "\"syntax\":\"include\""));
    /* System package `amsmath` stays LOCAL, never an unresolved row. */
    ASSERT_EQ(dm_count(db, "SELECT COUNT(*) FROM doc_link_unresolved"), 0);

    th_cleanup(tmp);
    PASS();
}

TEST(tex_edge_cases) {
    static const char *const EDGE_DOC =
        "\\label{lbl:preamble}\n"
        "\\href{https://example.com}{link}\n"
        "\\ref{bad\tkey}\n"
        "\\lstinputlisting{bad\tpath.c}\n"
        "\\section{Repeated}\\label{lbl:duphead}\n"
        "\\section{Repeated}\n"
        "\\section{Unique}\\label{sec:dup}\n"
        "\\ref{lbl:preamble} \\ref{lbl:duphead} \\ref{sec:dup} \\ref{sec:nope}\n"
        "\\input{../shared}\n"
        "\\input{../../escape}\n";

    CBMFileResult *r = dm_extract(EDGE_DOC, CBM_LANG_LATEX, "chapters/edge.tex");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->doc_links.failed);
    ASSERT_FALSE(tex_raw_has(r, "bad\t"));
    ASSERT_FALSE(tex_raw_has(r, "example.com"));
    cbm_free_result(r);

    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_dltex_edge_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char repo[512];
    char db[512];
    snprintf(repo, sizeof(repo), "%s/repo", tmp);
    snprintf(db, sizeof(db), "%s/g.db", tmp);

    th_write_file(TH_PATH(repo, "chapters/edge.tex"), EDGE_DOC);
    th_write_file(TH_PATH(repo, "shared.tex"), "\\section{Shared}\\label{sec:dup}\n");

    ASSERT_EQ(dm_index(repo, db, NULL), 0);

    /* Preamble label and duplicate-heading label both fall back to File node. */
    ASSERT_TRUE(
        tex_edge(db, "chapters.edge.Unique", "chapters.edge.tex.__file__", "\"syntax\":\"ref\""));
    /* Relative ../shared resolves to repo-root shared.tex. */
    ASSERT_TRUE(tex_edge(db, "chapters.edge.Unique", "shared.tex.__file__",
                         "\"syntax\":\"include\",\"tier\":\"exact\""));
    /* Duplicate \label{sec:dup} -> ambiguous; missing \ref and root-escaping .. -> missing. */
    ASSERT_EQ(dm_count(db, "SELECT COUNT(*) FROM doc_link_unresolved "
                           "WHERE raw = 'sec:dup' AND reason = 'ambiguous'"),
              1);
    ASSERT_EQ(dm_count(db, "SELECT COUNT(*) FROM doc_link_unresolved "
                           "WHERE raw = 'sec:nope' AND reason = 'missing'"),
              1);
    ASSERT_EQ(dm_count(db, "SELECT COUNT(*) FROM doc_link_unresolved "
                           "WHERE raw = '../../escape' AND reason = 'missing'"),
              1);

    th_cleanup(tmp);
    PASS();
}

SUITE(doc_links_tex) {
    RUN_TEST(tex_scan_structure);
    RUN_TEST(tex_resolve_pipeline);
    RUN_TEST(tex_links_incremental);
    RUN_TEST(tex_extended_syntax);
    RUN_TEST(tex_edge_cases);
}
