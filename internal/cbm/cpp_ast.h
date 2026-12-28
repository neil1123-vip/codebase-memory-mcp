#ifndef CBM_CPP_AST_H
#define CBM_CPP_AST_H

#include "cbm.h"
#include <string.h>

/* (name)(args) bypasses a function-like macro. Preserve the outer call span. */
static inline TSNode cbm_c_unwrap_callee(TSNode callee) {
    TSNode node = callee;
    while (!ts_node_is_null(node) && strcmp(ts_node_type(node), "parenthesized_expression") == 0 &&
           !ts_node_has_error(node)) {
        TSNode child = ts_node_named_child(node, 0);
        while (!ts_node_is_null(child) && ts_node_is_extra(child)) {
            child = ts_node_next_named_sibling(child);
        }
        node = child;
    }
    return !ts_node_is_null(node) && strcmp(ts_node_type(node), "identifier") == 0 ? node : callee;
}

/* The grammar treats char8_t as a primitive even in C++17, where it
 * can name a function. Require semantic evidence before linking it. */
static inline bool cbm_cpp_contextual_type_name(TSNode callee, const char *source) {
    return !ts_node_is_null(callee) && strcmp(ts_node_type(callee), "primitive_type") == 0 &&
           ts_node_end_byte(callee) - ts_node_start_byte(callee) == sizeof("char8_t") - 1 &&
           memcmp(source + ts_node_start_byte(callee), "char8_t", sizeof("char8_t") - 1) == 0;
}

/* Tree-sitter can give C++ conversions the same shape as calls. Restrict
 * the check to language keywords since identifiers like size_t may name
 * callable values, and class construction can invoke a constructor. */
static inline bool cbm_cpp_is_conversion_callee(TSNode callee, const char *source) {
    if (ts_node_is_null(callee)) {
        return false;
    }
    static const char *const named_casts[] = {"const_cast", "dynamic_cast", "reinterpret_cast",
                                              "static_cast", NULL};
    static const char *const fundamental_types[] = {
        "bool", "char",  "char16_t", "char32_t", "double", "float",   "int",
        "long", "short", "signed",   "unsigned", "void",   "wchar_t", NULL};
    const char *kind = ts_node_type(callee);
    const char *const *keywords = fundamental_types;
    if (strcmp(kind, "template_function") == 0) {
        callee = ts_node_child_by_field_name(callee, "name", 4);
        if (ts_node_is_null(callee) || strcmp(ts_node_type(callee), "identifier") != 0) {
            return false;
        }
        keywords = named_casts;
    } else if (strcmp(kind, "identifier") != 0 && strcmp(kind, "primitive_type") != 0 &&
               strcmp(kind, "sized_type_specifier") != 0) {
        return false;
    }

    uint32_t start = ts_node_start_byte(callee);
    uint32_t length = ts_node_end_byte(callee) - start;
    for (const char *const *keyword = keywords; *keyword; keyword++) {
        if (length == strlen(*keyword) && memcmp(source + start, *keyword, length) == 0) {
            return true;
        }
    }
    return false;
}

#endif
