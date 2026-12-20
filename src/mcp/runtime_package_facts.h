#ifndef CBM_RUNTIME_PACKAGE_FACTS_H
#define CBM_RUNTIME_PACKAGE_FACTS_H

#include <stdint.h>

/* The npm archive matches graph-ui/package-lock.json. These offsets address
 * declaration names in its unmodified package/lib/coreBundle.js member. */
static const char runtime_package_name[] = "playwright-core";
static const char runtime_package_version[] = "1.62.1";
static const char runtime_package_integrity[] =
    "sha512-wPYSwEBJY9GHraISXqyqtx0na0LpO3XEX7jNDhntbex7tzUS7kLnZsOlFruFJB4Hi/"
    "rhDMjXGqHewDZ68nYZVw==";
static const char runtime_package_path[] = "lib/coreBundle.js";
static const char runtime_package_sha256[] =
    "9393fa79e1c67c74edc26b610d65a4f7ed73d345a762465cc88340a33a2454ac";

typedef struct {
    const char *member;
    uint32_t start;
    uint32_t end;
    const char *route_callee;
    uint32_t route_breakpoint_line;
} runtime_package_member_t;

enum { RUNTIME_PAGE_ROUTE, RUNTIME_CONTEXT_ROUTE, RUNTIME_ROUTE_FULFILL };

static const runtime_package_member_t runtime_package_members[] = {
    [RUNTIME_PAGE_ROUTE] = {"Page.route", 2883148, 2883153, "page.route", 61325},
    [RUNTIME_CONTEXT_ROUTE] = {"BrowserContext.route", 2914332, 2914337, "page.context().route",
                               62088},
    [RUNTIME_ROUTE_FULFILL] = {"Route.fulfill", 2802071, 2802078, ".fulfill", 59346},
};

#endif
