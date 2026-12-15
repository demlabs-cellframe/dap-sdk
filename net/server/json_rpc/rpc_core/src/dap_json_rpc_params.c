#include "dap_json_rpc_params.h"
#include "dap_string.h"
#include "json_util.h"
#include "dap_common.h"
#include "dap_enc_base64.h"
#include <ctype.h>

#define LOG_TAG "dap_json_rpc_params"

dap_json_rpc_param_t* dap_json_rpc_create_param(void * data, dap_json_rpc_type_param_t type)
{
    dap_json_rpc_param_t param = { .type = type, .value_param = data };
    return DAP_DUP(&param);
}

dap_json_rpc_params_t* dap_json_rpc_params_create(void)
{
    return DAP_NEW_Z(dap_json_rpc_params_t);
}

void dap_json_rpc_params_add_data(dap_json_rpc_params_t *a_params, const void *a_value,
                                  dap_json_rpc_type_param_t a_type)
{
    dap_json_rpc_param_t *new_param = DAP_NEW_Z_RET_IF_FAIL(dap_json_rpc_param_t);
    new_param->type = a_type;
    size_t value_size;

    switch (a_type) {
        case TYPE_PARAM_STRING:
            new_param->value_param = dap_strdup((char*)a_value);
            break;
        case TYPE_PARAM_BOOLEAN:
            new_param->value_param = DAP_DUP((bool*)a_value);
            break;
        case TYPE_PARAM_INTEGER:
            new_param->value_param = DAP_DUP((int64_t*)a_value);
            break;
        case TYPE_PARAM_DOUBLE:
            new_param->value_param = DAP_DUP((double*)a_value);
            break;
        default:
            new_param->value_param = NULL;
            break;
    }
    dap_json_rpc_params_add_param(a_params, new_param);
}

void dap_json_rpc_params_add_param(dap_json_rpc_params_t *a_params, dap_json_rpc_param_t *a_param)
{
    // Grow geometrically: realloc-per-element made N-param requests O(N^2)
    if (a_params->length >= a_params->capacity) {
        uint32_t l_new_cap = a_params->capacity ? a_params->capacity * 2 : 4;
        dap_json_rpc_param_t **new_params = DAP_REALLOC_COUNT_RET_IF_FAIL(a_params->params, l_new_cap);
        a_params->params = new_params;
        a_params->capacity = l_new_cap;
    }
    a_params->params[a_params->length] = a_param;
    ++a_params->length;
}

void dap_json_rpc_param_remove(dap_json_rpc_param_t *param)
{
    dap_return_if_fail(param);
    DAP_DEL_MULTY(param->value_param, param);
}

void dap_json_rpc_params_remove_all(dap_json_rpc_params_t *a_params)
{
    dap_return_if_fail(a_params);
    for (uint32_t i=0x0 ; i < dap_json_rpc_params_length(a_params); i++){
        dap_json_rpc_param_remove(a_params->params[i]);
    }
    DAP_DEL_MULTY(a_params->params, a_params);
}

uint32_t dap_json_rpc_params_length(dap_json_rpc_params_t *a_params)
{
    return a_params ? a_params->length : 0;
}

void *dap_json_rpc_params_get(dap_json_rpc_params_t *a_params, uint32_t index)
{
    return a_params && a_params->length > index ? a_params->params[index]->value_param : NULL;
}

dap_json_rpc_type_param_t dap_json_rpc_params_get_type_param(dap_json_rpc_params_t *a_params, uint32_t index)
{
    return a_params && a_params->length > index ? a_params->params[index]->type : TYPE_PARAM_NULL;
}

dap_json_rpc_params_t * dap_json_rpc_params_create_from_array_list(json_object *a_array_list)
{
    if (a_array_list == NULL)
        return NULL;
    if (json_object_get_type(a_array_list) != json_type_array) {
        log_it(L_ERROR, "JSON-RPC params must be an array, got %s",
               json_type_to_name(json_object_get_type(a_array_list)));
        return NULL;
    }
    dap_json_rpc_params_t *params = dap_json_rpc_params_create();
    if (!params)
        return NULL;
    int length = json_object_array_length(a_array_list);

    for (int i = 0; i < length; i++){
        json_object *jobj = json_object_array_get_idx(a_array_list, i);
        if (!jobj) {
            log_it(L_ERROR, "JSON-RPC params array: null element at index %d", i);
            dap_json_rpc_params_remove_all(params);
            return NULL;
        }
        json_type jobj_type = json_object_get_type(jobj);

        switch (jobj_type) {
            case json_type_string: {
                // add_data() strdups the value itself, so handing it the
                // json-owned string directly saves the extra copy (the
                // temporary strdup'd buffer used to be freed right below).
                dap_json_rpc_params_add_data(params, json_object_get_string(jobj), TYPE_PARAM_STRING);
                break;
            }
            case json_type_boolean: {
                bool l_bool_tmp = json_object_get_boolean(jobj);
                dap_json_rpc_params_add_data(params, &l_bool_tmp, TYPE_PARAM_BOOLEAN);
                break;
            }
            case json_type_int: {
                int64_t l_int_tmp = json_object_get_int64(jobj);
                dap_json_rpc_params_add_data(params, &l_int_tmp, TYPE_PARAM_INTEGER);
                break;
            }
            case json_type_double: {
                double l_double_tmp = json_object_get_double(jobj);
                dap_json_rpc_params_add_data(params, &l_double_tmp, TYPE_PARAM_DOUBLE);
                break;
            }
            default:
                dap_json_rpc_params_add_data(params, NULL, TYPE_PARAM_NULL);
        }
    }
    return params;
}

// A subcommand arrives as a string ("reward collect") or as an array
// (["reward","collect"]). Only the array or an explicit ';' used to work: a
// client sending the natural space-separated form produced one argv token
// "reward collect" and the node rejected it, which made reward and fee
// collection impossible over the JSON-RPC API. Split subcommand strings on
// whitespace as well as on ';'.
static void s_subcmd_append_tokens(dap_string_t *a_out, const char *a_str)
{
    if (!a_str)
        return;
    const char *p = a_str;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == ';'))
            ++p;
        const char *l_start = p;
        while (*p && !isspace((unsigned char)*p) && *p != ';')
            ++p;
        if (p > l_start) {
            dap_string_append_len(a_out, l_start, (ssize_t)(p - l_start));
            dap_string_append_c(a_out, ';');
        }
    }
}

// Encode an argument value that contains a command-line separator or a line
// break, so the semicolon-separated command line the CLI executor builds stays
// unambiguous. The server decodes arguments carrying DAP_CLI_PARAM_B64_PREFIX
// before dispatching them to the command.
static void s_arg_value_append(dap_string_t *a_out, const char *a_value)
{
    if (!a_value)
        return;
    if (strpbrk(a_value, ";\r\n")) {
        char *l_b64 = dap_enc_strdup_to_base64(a_value);
        dap_string_append(a_out, DAP_CLI_PARAM_B64_PREFIX);
        dap_string_append(a_out, l_b64 ? l_b64 : "");
        DAP_DELETE(l_b64);
    } else {
        dap_string_append(a_out, a_value);
    }
}

dap_json_rpc_params_t * dap_json_rpc_params_create_from_subcmd_and_args(json_object *a_subcmd, json_object *a_args, const char* a_method)
{
    if (a_method == NULL )
        return NULL;
    dap_json_rpc_params_t *params = dap_json_rpc_params_create();

    dap_string_t * l_str_tmp = dap_string_new("");
    // add subcmd to params
    dap_string_append_printf(l_str_tmp, "%s;", a_method);
    if(a_subcmd){
        enum json_type l_subcmd_type = json_object_get_type(a_subcmd);
        if(l_subcmd_type == json_type_array){
            int length = json_object_array_length(a_subcmd);
            
            for (int i = 0; i < length; i++){
                json_object *jobj = json_object_array_get_idx(a_subcmd, i);
                json_type jobj_type = json_object_get_type(jobj);

                if (jobj_type != json_type_string){
                    log_it(L_ERROR, "Bad subcommand type");
                    dap_string_free(l_str_tmp, true);
                    return NULL;
                }

                s_subcmd_append_tokens(l_str_tmp, json_object_get_string(jobj));
            }
        } else if (l_subcmd_type == json_type_string) { 
            s_subcmd_append_tokens(l_str_tmp, json_object_get_string(a_subcmd));
        } else {
            return log_it(L_CRITICAL, "Subcomand must be array or string type."), dap_string_free(l_str_tmp, true),  NULL;
        }
    }

    if (a_args){
        if (json_object_get_type(a_args) != json_type_object) {
            log_it(L_ERROR, "Arguments must be JSON object type, got %s", 
                   json_type_to_name(json_object_get_type(a_args)));
            dap_string_free(l_str_tmp, true);
            return NULL;
        }
        json_object_object_foreach(a_args, key, val){
            const char *l_key_str = (key && key[0] == '-') ? key + 1 : key;
            if (!l_key_str || !*l_key_str) {
                log_it(L_ERROR, "Bad argument key");
                dap_string_free(l_str_tmp, true);
                return NULL;
            }
            enum json_type l_arg_type = json_object_get_type(val);
            if (l_arg_type == json_type_array) {
                int length = json_object_array_length(val);
                dap_string_t *l_val = dap_string_new("");
                if (!l_val) {
                    dap_string_free(l_str_tmp, true);
                    return NULL;
                }
                for (int i = 0; i < length; i++) {
                    json_object *jobj = json_object_array_get_idx(val, i);
                    if (!jobj) {
                        dap_string_free(l_val, true);
                        dap_string_free(l_str_tmp, true);
                        return NULL;
                    }
                    if (i)
                        dap_string_append_c(l_val, ',');
                    if (json_object_get_type(jobj) == json_type_string)
                        dap_string_append(l_val, json_object_get_string(jobj));
                    else if (json_object_get_type(jobj) == json_type_null)
                        continue;
                    else
                        dap_string_append(l_val, json_object_get_string(jobj));
                }
                dap_string_append_printf(l_str_tmp, "-%s;", l_key_str);
                s_arg_value_append(l_str_tmp, l_val->str);
                dap_string_append_c(l_str_tmp, ';');
                dap_string_free(l_val, true);
                continue;
            }
            const char *l_val_str = NULL;
            if (l_arg_type == json_type_boolean) {
                if (!json_object_get_boolean(val))
                    continue;   // false: flag not present
                l_val_str = ""; // true: bare flag, same as the documented empty string
            } else if (l_arg_type == json_type_null) {
                l_val_str = "";
            } else {
                // json-c renders numbers and objects too, so a client sending
                // "fee": 200000000000000000 as a JSON number is not rejected.
                l_val_str = json_object_get_string(val);
                if (!l_val_str)
                    l_val_str = "";
            }
            dap_string_append_printf(l_str_tmp, "-%s;", l_key_str);
            s_arg_value_append(l_str_tmp, l_val_str);
            dap_string_append_c(l_str_tmp, ';');
        }
    }

    l_str_tmp->str[strlen(l_str_tmp->str) - 1] = '\0';

    dap_json_rpc_params_add_data(params, l_str_tmp->str, TYPE_PARAM_STRING);
    dap_string_free(l_str_tmp, true);

    return params;
}

char *dap_json_rpc_params_get_string_json(dap_json_rpc_params_t * a_params)
{
    dap_return_val_if_fail(a_params, NULL);

    json_object *jobj_array = json_object_new_array();
    if (!jobj_array)
        return log_it(L_CRITICAL, "Failed to create JSON array"), NULL;

    for (uint32_t i = 0; i < a_params->length; i++){
        json_object *jobj_tmp = NULL;

        switch (a_params->params[i]->type) {
            case TYPE_PARAM_NULL:
                jobj_tmp = json_object_new_object();
                break;
            case TYPE_PARAM_STRING:
                jobj_tmp = json_object_new_string((char*)a_params->params[i]->value_param);
                break;
            case TYPE_PARAM_INTEGER:
                jobj_tmp = json_object_new_int64(*((int64_t*)a_params->params[i]->value_param));
                break;
            case TYPE_PARAM_DOUBLE:
                jobj_tmp = json_object_new_double(*((double*)a_params->params[i]->value_param));
                break;
            case TYPE_PARAM_BOOLEAN:
                jobj_tmp = json_object_new_boolean(*((bool*)a_params->params[i]->value_param));
                break;
            default:
                log_it(L_CRITICAL, "Invalid parameter type");
                json_object_put(jobj_array);
                return NULL;
        }
        json_object_array_add(jobj_array, jobj_tmp);
    };
    char *l_str = dap_strdup( json_object_to_json_string(jobj_array) );
    json_object_put(jobj_array);
    return l_str;
}

