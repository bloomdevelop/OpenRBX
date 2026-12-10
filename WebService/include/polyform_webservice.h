/*
 * polyform_webservice.h — stable C ABI between the polyform WebService
 * (Zig) and a WebService engine (normally C++).
 *
 * This header is intentionally restricted to C11 (and C++17 via
 * `extern "C"` guards): fixed-width integer types, UTF-8 NUL-terminated
 * strings, plain structs and enums.  No STL, no C++ classes, no Zig
 * slices cross this boundary.
 *
 * Ownership rules (the whole contract in one paragraph):
 *  - Every string or array handed to Zig is allocated by the engine and
 *    stays valid until Zig calls the matching `pfws_free_*` function.
 *  - `out_error` always receives either NULL (success) or an
 *    engine-allocated message (failure).  Zig copies what it needs and
 *    then calls `pfws_free_string`.
 *  - Result arrays from `pfws_env_eval` / `pfws_engine_take_logs` are
 *    released with `pfws_free_values` / `pfws_free_logs`.
 *  - `pfws_engine_create` rejects any `abi_version != PFWS_ABI_VERSION`.
 */
#ifndef POLYFORM_WEBSERVICE_H
#define POLYFORM_WEBSERVICE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PFWS_ABI_VERSION 1u

/* Method language for pfws_env_eval. */
typedef enum pfws_language {
    PFWS_LANG_LUA = 0,
    PFWS_LANG_SCHEME = 1
} pfws_language;

/* Engine status codes. */
typedef enum pfws_status {
    PFWS_OK = 0,
    PFWS_ERR_INVALID_ARG = 1,
    PFWS_ERR_NOT_FOUND = 2,
    PFWS_ERR_EVAL = 3,
    PFWS_ERR_UNSUPPORTED_LANG = 4,
    PFWS_ERR_INTERNAL = 5
} pfws_status;

/* Lua value types.  Scalars travel as text; tables nest. */
typedef enum pfws_value_type {
    PFWS_VALUE_NIL = 0,
    PFWS_VALUE_BOOLEAN = 1,
    PFWS_VALUE_NUMBER = 2,
    PFWS_VALUE_STRING = 3,
    PFWS_VALUE_TABLE = 4
} pfws_value_type;

typedef struct pfws_value {
    pfws_value_type type;
    const char *text;               /* scalar payload, UTF-8, may be NULL for nil */
    const struct pfws_value *items; /* table children, NULL when count == 0 */
    size_t count;
} pfws_value;

typedef struct pfws_string_list {
    const char *const *items;
    size_t count;
} pfws_string_list;

typedef struct pfws_eval_request {
    pfws_language language;
    const char *source;
    const char *chunk_name;
    pfws_string_list args;          /* each arg encoded as text (Lua-compatible) */
} pfws_eval_request;

typedef enum pfws_log_level {
    PFWS_LOG_OUTPUT = 0,
    PFWS_LOG_INFO = 1,
    PFWS_LOG_WARNING = 2,
    PFWS_LOG_ERROR = 3
} pfws_log_level;

typedef struct pfws_log_message {
    pfws_log_level level;
    double time;
    const char *text;
} pfws_log_message;

typedef struct pfws_options {
    uint32_t abi_version;           /* must equal PFWS_ABI_VERSION */
    uint32_t reserved;
    void *user_data;
    void (*log_sink)(pfws_log_level, const char *, void *); /* optional */
} pfws_options;

typedef struct pfws_engine pfws_engine;
typedef struct pfws_environment pfws_environment;

uint32_t pfws_abi_version(void);
pfws_status pfws_engine_create(const pfws_options *opts, pfws_engine **out, const char **out_error);
void        pfws_engine_destroy(pfws_engine *engine);
pfws_status pfws_env_create(pfws_engine *engine, pfws_environment **out, const char **out_error);
void        pfws_env_destroy(pfws_environment *env);
pfws_status pfws_env_eval(pfws_environment *env, const pfws_eval_request *req, pfws_value **out_values,
                          size_t *out_count, const char **out_error);
pfws_status pfws_engine_take_logs(pfws_engine *engine, size_t max, pfws_log_message **out, size_t *out_count);
void        pfws_free_string(const char *s);
void        pfws_free_values(pfws_value *values, size_t count);
void        pfws_free_logs(pfws_log_message *msgs, size_t count);
/* Studio remote-play extensions (optional symbols, ABI v1 compatible).
 * Engines that do not export them are rejected by the Zig bridge with
 * error.Unsupported. `pfws_env_load_place` replaces the environment's
 * DataModel contents with a serialized place (Roblox XML), switches the
 * environment to manual stepping (its internal run thread is stopped),
 * creates a ScriptContext if the place has none, and puts RunService in
 * the running state. `pfws_env_step` advances physics + scripts by dt
 * seconds and reports simulated time. `pfws_env_snapshot` returns a
 * malloc'd JSON document (release with pfws_free_string):
 *   {"time":<simTime>,"parts":[{"path":"Workspace#0/Part#0",
 *     "parentPath":"Workspace#0","name":...,"class":...,
 *     "cf":[px,py,pz,m00,m01,m02,m10,m11,m12,m20,m21,m22],
 *     "size":[x,y,z],"anchored":bool,"color":[r,g,b]}]}
 * Identity is a full name path ("Name#ordinal" segments, ordinal =
 * index among same-named siblings, from the DataModel's children):
 * Guid indices are per-process counters and do NOT survive the XML
 * round-trip, whereas paths are computed identically on both sides. */
pfws_status pfws_env_load_place(pfws_environment *env, const char *xml, size_t len, const char **out_error);
pfws_status pfws_env_step(pfws_environment *env, double dt, double *out_time, const char **out_error);
pfws_status pfws_env_snapshot(pfws_environment *env, char **out_json, const char **out_error);
/* Drive one part to an absolute CFrame (12 doubles: translation xyz then
 * rotation rows m00..m22, matching the snapshot "cf" array). Used for the
 * client-authoritative character: Studio simulates its own character and
 * streams part transforms here; the engine character copy is anchored at
 * load time so world physics collides against it without integrating it. */
pfws_status pfws_env_set_part(pfws_environment *env, const char *path, const double *cf12, const char **out_error);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* POLYFORM_WEBSERVICE_H */
