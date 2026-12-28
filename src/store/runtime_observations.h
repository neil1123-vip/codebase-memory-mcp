#ifndef CBM_RUNTIME_OBSERVATIONS_H
#define CBM_RUNTIME_OBSERVATIONS_H

#include "store/store.h"

#define CBM_RUNTIME_OBSERVATION_SUFFIX ".runtime.sqlite"
#define CBM_RUNTIME_REPOSITORY_MODULE_PREFIX "repo:"
#define CBM_RUNTIME_EDGE_DOM_APPEND_SCHEMA "cbm-edge-dom-append-capture-v1"
#define CBM_RUNTIME_EDGE_MODULE "msedge.dll"
#define CBM_RUNTIME_EDGE_DOM_APPEND_MEMBER "Element.prototype.append"
#define CBM_RUNTIME_EDGE_DOM_FRAGMENT_APPEND_MEMBER "DocumentFragment.prototype.append"
#define CBM_RUNTIME_NODE_TEST_SCHEMA "cbm-node-test-context-capture-v1"
#define CBM_RUNTIME_NODE_TEST_MODULE "node:internal/test_runner/test"
#define CBM_RUNTIME_NODE_TEST_MEMBER_PREFIX "TestContext.prototype."

enum {
    CBM_RUNTIME_OBSERVATION_CONFLICT = -3,
    CBM_RUNTIME_OBSERVATION_LIMIT = -4,
    CBM_RUNTIME_OBSERVATION_MAX_SITES = 32,
    CBM_RUNTIME_OBSERVATION_MAX_PROVENANCE = 65536,
};

typedef struct {
    const char *path;
    const char *sha256;
    uint32_t start_byte;
    uint32_t end_byte;
    const char *qn;
} cbm_runtime_endpoint_t;

typedef struct {
    const char *name;
    const char *version;
    const char *integrity;
} cbm_runtime_package_identity_t;

typedef struct {
    cbm_runtime_endpoint_t caller;
    cbm_runtime_endpoint_t target;
    const char *caller_leaf;
    const char *target_label;
    cbm_runtime_package_identity_t target_package;
    bool target_is_host;
} cbm_runtime_observation_t;

typedef struct {
    const char *provenance_json;
    const char *accepted_generation;
    const char *first_seen;
    cbm_runtime_observation_t site;
} cbm_runtime_observation_row_t;

typedef bool (*cbm_runtime_observation_visit_fn)(const cbm_runtime_observation_row_t *row,
                                                 void *userdata);

/* Writes one prevalidated batch beside graph_path. root_path is the normalized
 * indexed root. digests are lowercase SHA-256. provenance_json is a NUL-terminated
 * JSON object, stored byte-for-byte. Caller ranges use raw source bytes.
 * For source targets the range covers the declaration's name. Package sites have all
 * three target_package fields, a package-relative target path, NULL target.qn
 * and a package member in target_label. Declaration sites have no package
 * fields, a declaration QN and its graph label. Host sites set target_is_host,
 * use the module name and digest as target.path and target.sha256, have zero
 * range, NULL target.qn, no package fields and the member name as target_label.
 *
 * Exact sites replay without changing first_seen or accepted_generation. A later
 * batch with the same root, digest and provenance may add sites up to the run
 * limit. A conflicting provenance or site rolls back the whole batch and
 * returns CBM_RUNTIME_OBSERVATION_CONFLICT. A host run may contain multiple
 * sites for a repository module with the same path and hash or an approved
 * native batch schema with a single module and member.
 * Exceeding the total site limit
 * rolls back with CBM_RUNTIME_OBSERVATION_LIMIT. On success, added receives
 * the number of new sites when supplied. Other failures return CBM_STORE_ERR.
 */
int cbm_runtime_observations_put(const char *graph_path, const char *root_path,
                                 const char *report_sha256, const char *provenance_json,
                                 const char *accepted_generation,
                                 const cbm_runtime_observation_t *sites, size_t count,
                                 size_t *added);

/* Visits this run's stored sites in caller path and byte order. Row and string
 * lifetimes end when the callback returns. False aborts with CBM_STORE_ERR.
 * Missing sidecar or run returns CBM_STORE_NOT_FOUND. The read never creates
 * the database. A successful read provides historical evidence for revalidation
 * against the current graph/source by the caller.
 */
int cbm_runtime_observations_read(const char *graph_path, const char *root_path,
                                  const char *report_sha256, cbm_runtime_observation_visit_fn visit,
                                  void *userdata);

/* Owner must exclude concurrent accesses during project deletion. Missing files
 * count as success. Returns CBM_STORE_ERR if cleanup fails.
 */
int cbm_runtime_observations_delete(const char *graph_path);

#endif
