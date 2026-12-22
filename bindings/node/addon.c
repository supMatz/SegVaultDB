/*
SCOPO: addon N-API di Node per libsegvault.so (EC1): open/query/close sincroni, JSON in stringa.
       index.js fa il parse e trasforma gli errori in eccezioni.
*/
#include <node_api.h>
#include <stdlib.h>
#include "embed.h"

static char* arg_str(napi_env env, napi_value v) {
    size_t n = 0;
    if (napi_get_value_string_utf8(env, v, NULL, 0, &n) != napi_ok) return NULL;
    char* s = malloc(n + 1);
    if (s && napi_get_value_string_utf8(env, v, s, n + 1, &n) != napi_ok) { free(s); s = NULL; }
    return s;
}

static napi_value js_open(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1], out;
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    char* dir = argc ? arg_str(env, argv[0]) : NULL;
    if (!dir) { napi_throw_type_error(env, NULL, "open(dir): dir must be a string"); return NULL; }
    int rc = svdb_open(dir);
    free(dir);
    if (rc != 0) { napi_throw_error(env, NULL, svdb_errmsg()); return NULL; }
    napi_get_undefined(env, &out);
    return out;
}

static napi_value js_query(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2], out;
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    char* sql = argc >= 1 ? arg_str(env, argv[0]) : NULL;
    if (!sql) { napi_throw_type_error(env, NULL, "query(sql, paramsJson): sql must be a string"); return NULL; }
    char* params = argc >= 2 ? arg_str(env, argv[1]) : NULL;   // undefined/null: nessun parametro
    char* res = svdb_query(sql, params);
    free(sql);
    free(params);
    if (!res) { napi_throw_error(env, NULL, "out of memory"); return NULL; }
    napi_status st = napi_create_string_utf8(env, res, NAPI_AUTO_LENGTH, &out);
    svdb_free(res);
    if (st != napi_ok) { napi_throw_error(env, NULL, "result too large for a JavaScript string"); return NULL; }
    return out;
}

static napi_value js_close(napi_env env, napi_callback_info info) {
    napi_value out;
    svdb_close();
    napi_get_undefined(env, &out);
    return out;
}

static napi_value js_version(napi_env env, napi_callback_info info) {
    napi_value out;
    napi_create_string_utf8(env, svdb_version(), NAPI_AUTO_LENGTH, &out);
    return out;
}

static napi_value init(napi_env env, napi_value exports) {
    napi_property_descriptor d[] = {
        { "open", NULL, js_open, NULL, NULL, NULL, napi_default, NULL },
        { "query", NULL, js_query, NULL, NULL, NULL, napi_default, NULL },
        { "close", NULL, js_close, NULL, NULL, NULL, napi_default, NULL },
        { "version", NULL, js_version, NULL, NULL, NULL, napi_default, NULL },
    };
    napi_define_properties(env, exports, sizeof(d) / sizeof(d[0]), d);
    return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, init)
