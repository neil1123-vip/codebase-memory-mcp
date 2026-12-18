#ifndef CBM_RUST_AST_H
#define CBM_RUST_AST_H

#include "cbm.h"
#include <string.h>

/* Only a direct Self::item path. In Self::make().run(), the field expression
 * belongs to run's own receiver. Parentheses and turbofish preserve the path. */
static inline TSNode cbm_rust_self_item(TSNode expr, const char *source) {
    while (!ts_node_is_null(expr)) {
        const char *kind = ts_node_type(expr);
        if (strcmp(kind, "generic_function") == 0) {
            expr = ts_node_child_by_field_name(expr, "function", 8);
        } else if (strcmp(kind, "parenthesized_expression") == 0) {
            TSNode inner = {0};
            for (uint32_t i = 0; i < ts_node_named_child_count(expr); i++) {
                TSNode child = ts_node_named_child(expr, i);
                if (!ts_node_is_extra(child)) {
                    inner = child;
                    break;
                }
            }
            expr = inner;
        } else {
            if (strcmp(kind, "scoped_identifier") == 0) {
                TSNode path = ts_node_child_by_field_name(expr, "path", 4);
                if (!ts_node_is_null(path) &&
                    ts_node_end_byte(path) - ts_node_start_byte(path) == 4 &&
                    memcmp(source + ts_node_start_byte(path), "Self", 4) == 0)
                    return ts_node_child_by_field_name(expr, "name", 4);
            }
            break;
        }
    }
    return (TSNode){0};
}

/* A blanket impl's type parameter shadows a use of the same name. */
static inline bool cbm_rust_impl_has_type_param(TSNode impl, const char *name, const char *source) {
    TSNode params = ts_node_child_by_field_name(impl, "type_parameters", 15);
    if (ts_node_is_null(params))
        return false;
    for (uint32_t i = 0; i < ts_node_named_child_count(params); i++) {
        TSNode param = ts_node_named_child(params, i);
        const char *kind = ts_node_type(param);
        if (strcmp(kind, "type_parameter") == 0)
            param = ts_node_child_by_field_name(param, "name", 4);
        else if (strcmp(kind, "constrained_type_parameter") == 0)
            param = ts_node_child_by_field_name(param, "left", 4);
        else if (strcmp(kind, "type_identifier") != 0)
            continue;
        if (!ts_node_is_null(param) &&
            ts_node_end_byte(param) - ts_node_start_byte(param) == strlen(name) &&
            memcmp(source + ts_node_start_byte(param), name, strlen(name)) == 0)
            return true;
    }
    return false;
}

#endif
