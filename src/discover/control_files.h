#ifndef CBM_CONTROL_FILES_H
#define CBM_CONTROL_FILES_H

#include <stdbool.h>
#include <string.h>

/* These files can shape the index without being discovered as sources. */
static inline bool cbm_is_semantic_control_file(bool at_root, const char *name) {
    bool root_control =
        at_root && (strcmp(name, ".cbmignore") == 0 || strcmp(name, ".codebase-memory.json") == 0);
    static const char DOCKERIGNORE[] = ".dockerignore";
    static const char GEMSPEC[] = ".gemspec";
    size_t len = strlen(name);
    bool dockerignore = len >= sizeof(DOCKERIGNORE) - 1 &&
                        strcmp(name + len - (sizeof(DOCKERIGNORE) - 1), DOCKERIGNORE) == 0;
    bool package_control =
        strcmp(name, "package.json") == 0 || strcmp(name, "go.mod") == 0 ||
        strcmp(name, "Cargo.toml") == 0 || strcmp(name, "pyproject.toml") == 0 ||
        strcmp(name, "composer.json") == 0 || strcmp(name, "pubspec.yaml") == 0 ||
        strcmp(name, "pom.xml") == 0 || strcmp(name, "build.gradle") == 0 ||
        strcmp(name, "build.gradle.kts") == 0 || strcmp(name, "mix.exs") == 0 ||
        strcmp(name, "Package.swift") == 0 ||
        (len >= sizeof(GEMSPEC) - 1 && strcmp(name + len - (sizeof(GEMSPEC) - 1), GEMSPEC) == 0);
    return strcmp(name, ".gitignore") == 0 || root_control || package_control || dockerignore;
}

#endif
