/*
 * test_route_canon.c — Unit tests for cbm_route_canon_path().
 *
 * Verifies that framework-specific route-parameter placeholder syntaxes
 * (":id", "{id}", "<id>", "${id}") collapse to a single "{}" token so that a
 * client call site and a server handler rendezvous on the same Route QN
 * regardless of the language/framework that produced each side.
 * See src/pipeline/pass_route_nodes.c.
 */
#include "test_framework.h"
#include "graph_buffer/graph_buffer.h"
#include "pipeline/pipeline_internal.h"

#include <string.h>

TEST(route_canon_static_unchanged) {
    char b[128];
    ASSERT_STR_EQ(cbm_route_canon_path("/products/categories", b, sizeof(b)),
                  "/products/categories");
    PASS();
}

TEST(route_canon_colon_param) {
    char b[128];
    ASSERT_STR_EQ(cbm_route_canon_path("/players/:id", b, sizeof(b)), "/players/{}");
    PASS();
}

TEST(route_canon_brace_param) {
    char b[128];
    ASSERT_STR_EQ(cbm_route_canon_path("/players/{id}", b, sizeof(b)), "/players/{}");
    PASS();
}

/* The core invariant: Axum "{id}" and a JS client ":id" must converge. */
TEST(route_canon_colon_and_brace_converge) {
    char a[128];
    char c[128];
    cbm_route_canon_path("/clients/{id}/authorized-users", a, sizeof(a));
    cbm_route_canon_path("/clients/:clientId/authorized-users", c, sizeof(c));
    ASSERT_STR_EQ(a, c);
    ASSERT_STR_EQ(a, "/clients/{}/authorized-users");
    PASS();
}

/* Parameter names are intentionally discarded ("{id}" == ":requestId"). */
TEST(route_canon_param_name_agnostic) {
    char a[128];
    char c[128];
    cbm_route_canon_path("/link-requests/{id}/status", a, sizeof(a));
    cbm_route_canon_path("/link-requests/:requestId/status", c, sizeof(c));
    ASSERT_STR_EQ(a, c);
    PASS();
}

TEST(route_canon_angle_param) {
    char b[128];
    ASSERT_STR_EQ(cbm_route_canon_path("/users/<int:id>", b, sizeof(b)), "/users/{}");
    PASS();
}

TEST(route_canon_template_interpolation) {
    char b[128];
    ASSERT_STR_EQ(cbm_route_canon_path("/players/${playerId}", b, sizeof(b)), "/players/{}");
    PASS();
}

TEST(route_canon_multiple_params) {
    char b[128];
    ASSERT_STR_EQ(cbm_route_canon_path("/orders/{id}/items/{itemIndex}", b, sizeof(b)),
                  "/orders/{}/items/{}");
    PASS();
}

TEST(route_canon_compound_colon_and_brace_converge) {
    char express[128];
    char openapi[128];
    cbm_route_canon_path("/files/prefix-:name.:ext", express, sizeof(express));
    cbm_route_canon_path("/files/prefix-{name}.{ext}", openapi, sizeof(openapi));
    ASSERT_STR_EQ(express, "/files/prefix-{}.{}");
    ASSERT_STR_EQ(express, openapi);
    PASS();
}

/* A colon immediately following a word character remains literal. */
TEST(route_canon_colon_mid_segment_is_literal) {
    char b[128];
    ASSERT_STR_EQ(cbm_route_canon_path("/a/b:c", b, sizeof(b)), "/a/b:c");
    PASS();
}

TEST(route_canon_null_and_empty) {
    char b[8];
    ASSERT_STR_EQ(cbm_route_canon_path("", b, sizeof(b)), "");
    ASSERT_STR_EQ(cbm_route_canon_path(NULL, b, sizeof(b)), "");
    PASS();
}

/* A tight output buffer must still yield a bounded, NUL-terminated string. */
TEST(route_canon_truncation_safe) {
    char b[6];
    const char *r = cbm_route_canon_path("/players/:id", b, sizeof(b));
    ASSERT(strlen(r) < sizeof(b));
    PASS();
}

TEST(route_canon_strips_query_string) {
    char b[128];
    ASSERT_STR_EQ(cbm_route_canon_path("/api/daily?date={}", b, sizeof(b)), "/api/daily");
    ASSERT_STR_EQ(cbm_route_canon_path("/api/daily?x=1", b, sizeof(b)), "/api/daily");
    ASSERT_STR_EQ(cbm_route_canon_path("/api/items/:id?expand=true", b, sizeof(b)),
                  "/api/items/{}");
    PASS();
}

TEST(route_canon_strips_fragment) {
    char b[128];
    ASSERT_STR_EQ(cbm_route_canon_path("/api/daily#top", b, sizeof(b)), "/api/daily");
    ASSERT_STR_EQ(cbm_route_canon_path("/api/items/{id}#details", b, sizeof(b)), "/api/items/{}");
    PASS();
}

static int count_edges_to(cbm_gbuf_t *gb, int64_t src_id, int64_t tgt_id, const char *type) {
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_source_type(gb, src_id, type, &edges, &count);
    int hits = 0;
    for (int i = 0; i < count; i++) {
        if (edges[i]->target_id == tgt_id) {
            hits++;
        }
    }
    return hits;
}

/* FE custom wrapper api('/api/items?q=1') emits ANY route; Go 1.22+
 * mux.HandleFunc("GET /api/items", handleItems) emits GET route. When no
 * __route__ANY__/api/items handler exists, create_route_nodes links the
 * HTTP_CALLS caller to __route__GET__/api/items so DATA_FLOWS connects them. */
TEST(route_nodes_link_any_http_caller_to_method_handler) {
    cbm_gbuf_t *gb = cbm_gbuf_new("proj", "/tmp/proj");
    ASSERT_NOT_NULL(gb);

    int64_t caller = cbm_gbuf_upsert_node(gb, "Function", "loadItems", "web.loadItems",
                                          "web/api.ts", 1, 5, "{}");
    int64_t handler = cbm_gbuf_upsert_node(gb, "Function", "handleItems", "api.handleItems",
                                           "api/server.go", 1, 10, "{}");
    int64_t any_route = cbm_gbuf_upsert_node(gb, "Route", "/api/items", "__route__ANY__/api/items",
                                             "", 0, 0, "{\"source\":\"arg_url\"}");
    int64_t get_route = cbm_gbuf_upsert_node(gb, "Route", "/api/items", "__route__GET__/api/items",
                                             "", 0, 0, "{\"method\":\"GET\"}");

    cbm_gbuf_insert_edge(gb, caller, any_route, "HTTP_CALLS",
                         "{\"callee\":\"api\",\"url_path\":\"/api/items\",\"via\":\"arg_url\"}");
    cbm_gbuf_insert_edge(gb, handler, get_route, "HANDLES", "{\"handler\":\"api.handleItems\"}");

    cbm_pipeline_create_route_nodes(gb);

    ASSERT_EQ(count_edges_to(gb, caller, get_route, "HTTP_CALLS"), 1);
    ASSERT_EQ(count_edges_to(gb, caller, handler, "DATA_FLOWS"), 1);

    cbm_gbuf_free(gb);
    PASS();
}

/* When __route__ANY__/api/items already has its own HANDLES edge, do not
 * fan out its HTTP_CALLS callers onto __route__GET__/api/items. */
TEST(route_nodes_any_with_own_handler_does_not_fan_out) {
    cbm_gbuf_t *gb = cbm_gbuf_new("proj", "/tmp/proj");
    ASSERT_NOT_NULL(gb);

    int64_t caller = cbm_gbuf_upsert_node(gb, "Function", "loadItems", "web.loadItems",
                                          "web/api.ts", 1, 5, "{}");
    int64_t any_handler = cbm_gbuf_upsert_node(gb, "Function", "anyHandler", "api.anyHandler",
                                               "api/server.go", 1, 5, "{}");
    int64_t get_handler = cbm_gbuf_upsert_node(gb, "Function", "getHandler", "api.getHandler",
                                               "api/server.go", 6, 10, "{}");
    int64_t any_route = cbm_gbuf_upsert_node(gb, "Route", "/api/items", "__route__ANY__/api/items",
                                             "", 0, 0, "{\"source\":\"arg_url\"}");
    int64_t get_route = cbm_gbuf_upsert_node(gb, "Route", "/api/items", "__route__GET__/api/items",
                                             "", 0, 0, "{\"method\":\"GET\"}");

    cbm_gbuf_insert_edge(gb, caller, any_route, "HTTP_CALLS",
                         "{\"callee\":\"api\",\"url_path\":\"/api/items\",\"via\":\"arg_url\"}");
    cbm_gbuf_insert_edge(gb, any_handler, any_route, "HANDLES", "{\"handler\":\"api.anyHandler\"}");
    cbm_gbuf_insert_edge(gb, get_handler, get_route, "HANDLES", "{\"handler\":\"api.getHandler\"}");

    cbm_pipeline_create_route_nodes(gb);

    ASSERT_EQ(count_edges_to(gb, caller, get_route, "HTTP_CALLS"), 0);
    ASSERT_EQ(count_edges_to(gb, caller, any_handler, "DATA_FLOWS"), 1);

    cbm_gbuf_free(gb);
    PASS();
}

SUITE(route_canon) {
    RUN_TEST(route_canon_static_unchanged);
    RUN_TEST(route_canon_colon_param);
    RUN_TEST(route_canon_brace_param);
    RUN_TEST(route_canon_colon_and_brace_converge);
    RUN_TEST(route_canon_param_name_agnostic);
    RUN_TEST(route_canon_angle_param);
    RUN_TEST(route_canon_template_interpolation);
    RUN_TEST(route_canon_multiple_params);
    RUN_TEST(route_canon_compound_colon_and_brace_converge);
    RUN_TEST(route_canon_colon_mid_segment_is_literal);
    RUN_TEST(route_canon_null_and_empty);
    RUN_TEST(route_canon_truncation_safe);
    RUN_TEST(route_canon_strips_query_string);
    RUN_TEST(route_canon_strips_fragment);
    RUN_TEST(route_nodes_link_any_http_caller_to_method_handler);
    RUN_TEST(route_nodes_any_with_own_handler_does_not_fan_out);
}
