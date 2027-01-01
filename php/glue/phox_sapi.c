/* The phox SAPI: the glue between PHP and its host.
 *
 * Life of an instance:
 *   init    module startup, reads php.ini from the host
 *   handle  a request or more, to warm opcache up
 *   seal    let go of host handles; the host snapshots the memory here
 * Each real request then starts from a copy-on-write clone of that snapshot,
 * calls `handle` once, and the clone is thrown away. */
#include "php.h"
#include "SAPI.h"
#include "php_ini.h"
#include "php_main.h"
#include "php_variables.h"
#include "zend_stream.h"
#include "zend_extensions.h"
#include "ext/opcache/ZendAccelerator.h"
#include <wasi/libc-environ.h>
#include <wasi/libc.h>
#include <wasi/wasip2.h>
#include "bindings/php.h"
#include "bindings/resume.h"

#if PHP_VERSION_ID < 80000
typedef int zend_result;
#endif
#if PHP_VERSION_ID < 80200
# include "ext/standard/php_lcg.h"
# include "ext/standard/basic_functions.h"
extern php_lcg_globals lcg_globals;
#endif

#if PHP_VERSION_ID < 70000
typedef int sapi_done_t;
typedef unsigned int sapi_len_t;
#else
typedef size_t sapi_done_t, sapi_len_t;
#endif

static php_request_t *current;
static size_t body_read;
/* Outlives PHP's request heap, so plain malloc. The host frees it. */
static struct { uint8_t *ptr; size_t len, cap; } out;
static php_response_t *response;

static char *bytes_dup(const uint8_t *ptr, size_t len)
{
	char *s = malloc(len + 1);
	memcpy(s, ptr, len);
	s[len] = 0;
	return s;
}

static const phox_php_types_field_t *request_header(const char *name)
{
	size_t len = strlen(name);
	for (size_t i = 0; i < current->headers.len; i++) {
		const phox_php_types_field_t *f = &current->headers.ptr[i];
		if (f->name.len == len && !strncasecmp((const char *) f->name.ptr, name, len)) {
			return f;
		}
	}
	return NULL;
}

/* ---- callbacks PHP makes ---- */

static sapi_done_t phox_ub_write(const char *str, sapi_len_t len)
{
	if (out.len + len > out.cap) {
		size_t cap = MAX(out.cap * 2, out.len + len + 8192);
		uint8_t *ptr = realloc(out.ptr, cap);
		if (!ptr) {
			return 0;
		}
		out.ptr = ptr;
		out.cap = cap;
	}
	memcpy(out.ptr + out.len, str, len);
	out.len += len;
	return len;
}

static int phox_send_headers(sapi_headers_struct *h)
{
	size_t n = zend_llist_count(&h->headers), i = 0;
	bool has_type = false;
	zend_llist_position pos;
	phox_php_types_field_t *list = calloc(n + 1, sizeof(*list));

	response->status = h->http_response_code ? h->http_response_code : 200;
	for (sapi_header_struct *e = zend_llist_get_first_ex(&h->headers, &pos); e; e = zend_llist_get_next_ex(&h->headers, &pos)) {
		const char *colon = memchr(e->header, ':', e->header_len);
		if (!colon) {
			continue;
		}
		const char *value = colon + 1, *end = e->header + e->header_len;
		while (value < end && *value == ' ') {
			value++;
		}
		php_string_dup_n(&list[i].name, e->header, colon - e->header);
		list[i].value.ptr = (uint8_t *) bytes_dup((const uint8_t *) value, end - value);
		list[i].value.len = end - value;
		has_type |= !strncasecmp(e->header, "content-type:", 13);
		i++;
	}
	if (!has_type) {
		char *type = sapi_get_default_content_type();
		php_string_dup(&list[i].name, "Content-Type");
		list[i].value.ptr = (uint8_t *) bytes_dup((uint8_t *) type, strlen(type));
		list[i].value.len = strlen(type);
		efree(type);
		i++;
	}
	response->headers.ptr = list;
	response->headers.len = i;
	return SAPI_HEADER_SENT_SUCCESSFULLY;
}

static sapi_done_t phox_read_post(char *buf, sapi_len_t want)
{
	size_t n = MIN(want, current->body.len - body_read);
	memcpy(buf, current->body.ptr + body_read, n);
	body_read += n;
	return n;
}

static char *phox_read_cookies(void)
{
	const phox_php_types_field_t *f = request_header("cookie");
	return f ? estrndup((const char *) f->value.ptr, f->value.len) : NULL;
}

static void phox_register_variables(zval *vars)
{
	for (size_t i = 0; i < current->server.len; i++) {
		const phox_php_types_field_t *f = &current->server.ptr[i];
		char *name = bytes_dup(f->name.ptr, f->name.len);
		php_register_variable_safe(name, (char *) f->value.ptr, f->value.len, vars);
		free(name);
	}
}

#if PHP_VERSION_ID < 70100
static void phox_log(char *message)
#elif PHP_VERSION_ID < 80000
static void phox_log(char *message, int type)
#else
static void phox_log(const char *message, int type)
#endif
{
	php_list_u8_t m = { (uint8_t *) message, strlen(message) };
	phox_php_host_log(&m);
}

extern zend_module_entry phox_pdo_mysql_module;

#if PHP_VERSION_ID < 80500
/* opcache is not a part of PHP yet, but an extension of the engine. Those normally come as a file
 * that php.ini names. A module's start is the last moment to add one. */
extern zend_extension zend_extension_entry;
static zend_result (*pdo_mysql_startup)(INIT_FUNC_ARGS);

static zend_result add_opcache(INIT_FUNC_ARGS)
{
	zend_register_extension(&zend_extension_entry, NULL);
	return pdo_mysql_startup(INIT_FUNC_ARGS_PASSTHRU);
}
#endif

static int phox_startup(sapi_module_struct *module)
{
#if PHP_VERSION_ID < 80500
	pdo_mysql_startup = phox_pdo_mysql_module.module_startup_func;
	phox_pdo_mysql_module.module_startup_func = add_opcache;
#endif
#if PHP_VERSION_ID < 80200
	return php_module_startup(module, &phox_pdo_mysql_module, 1);
#else
	return php_module_startup(module, &phox_pdo_mysql_module);
#endif
}

static sapi_module_struct phox_module = {
	.name = "phox",
	.pretty_name = "phox",
	.startup = phox_startup,
	.shutdown = php_module_shutdown_wrapper,
	.ub_write = phox_ub_write,
	.sapi_error = php_error,
	.send_headers = phox_send_headers,
	.read_post = phox_read_post,
	.read_cookies = phox_read_cookies,
	.register_server_variables = phox_register_variables,
	.log_message = phox_log,
	/* The host hands php.ini over. Never look for one in the sandbox. */
	.php_ini_ignore = 1,
#if PHP_VERSION_ID >= 50400
	.php_ini_ignore_cwd = 1,
#endif
};

/* ---- calls the host makes ---- */

/* libc asks the host for "the network" once and keeps the handle forever. A clone of the
 * snapshot starts without any handles, so it has to get one with the same number, before
 * anything else asks for a handle. */
extern network_borrow_network_t __wasi_sockets_utils__borrow_network(void);
static int32_t network;
static bool resumed = true;

static void phox_resume(void)
{
	int32_t handle;
	do {
		handle = wasi_sockets_instance_network_instance_network().__handle;
	} while (handle < network);
	if (handle != network) {
		abort();
	}
	resumed = true;
}

void exports_php_init(void)
{
	php_string_t ini;

	network = __wasi_sockets_utils__borrow_network().__handle;
	phox_php_host_ini(&ini);

#if PHP_VERSION_ID >= 70100
	zend_signal_startup();
#endif
	sapi_startup(&phox_module);
	/* The INI scanner reads a little past the end. */
	char *entries = calloc(1, ini.len + 64);
	memcpy(entries, ini.ptr, ini.len);
	php_string_free(&ini);
	phox_module.ini_entries = entries;
	if (phox_module.startup(&phox_module) == FAILURE) {
		abort();
	}
}

void exports_php_handle(php_request_t *req, php_list_string_t *changed, php_response_t *ret)
{
	const phox_php_types_field_t *type;
	if (!resumed) {
		phox_resume();
	}
	/* libc only does this by itself in getenv(), and PHP also looks at `environ`. */
	__wasilibc_ensure_environ();
	char *method = bytes_dup(req->method.ptr, req->method.len);
	char *uri = bytes_dup(req->uri.ptr, req->uri.len);
	char *query = bytes_dup(req->query.ptr, req->query.len);
	char *script = bytes_dup(req->script.ptr, req->script.len);
	char *content_type = NULL;

	memset(ret, 0, sizeof(*ret));
	memset(&out, 0, sizeof(out));
	ret->status = 500;
	response = ret;
	current = req;
	body_read = 0;
	if ((type = request_header("content-type"))) {
		content_type = bytes_dup(type->value.ptr, type->value.len);
	}

	SG(server_context) = (void *) 1;
	SG(request_info).request_method = method;
	SG(request_info).request_uri = uri;
	SG(request_info).query_string = query;
	SG(request_info).path_translated = script;
	SG(request_info).content_type = content_type;
	SG(request_info).content_length = req->body.len;
	SG(request_info).proto_num = 1001;
	SG(sapi_headers).http_response_code = 200;

	zend_first_try {
		if (php_request_startup() == SUCCESS) {
			for (size_t i = 0; i < changed->len; i++) {
#if PHP_VERSION_ID < 80100
				char *path = bytes_dup(changed->ptr[i].ptr, changed->ptr[i].len);
				zend_accel_invalidate(path, changed->ptr[i].len, true);
				free(path);
#else
				zend_string *path = zend_string_init((char *) changed->ptr[i].ptr, changed->ptr[i].len, 0);
				zend_accel_invalidate(path, true);
				zend_string_release(path);
#endif
			}
			zend_file_handle file;
#if PHP_VERSION_ID < 70400
			memset(&file, 0, sizeof(file));
			file.type = ZEND_HANDLE_FILENAME;
			file.filename = script;
#else
			zend_stream_init_filename(&file, script);
#endif
#if PHP_VERSION_ID < 80100
			php_execute_script(&file); /* and it closes the file */
#else
			file.primary_script = 1;
			php_execute_script(&file);
			zend_destroy_file_handle(&file);
#endif
		}
	} zend_catch {
	} zend_end_try();
	ret->exit_status = EG(exit_status);
	php_request_shutdown(NULL);

	SG(server_context) = NULL;
	SG(request_info).path_translated = NULL;
	SG(request_info).content_type = NULL;
	current = NULL;
	response = NULL;
	ret->body.ptr = out.ptr;
	ret->body.len = out.len;
	memset(&out, 0, sizeof(out));

	free(method);
	free(uri);
	free(query);
	free(script);
	free(content_type);
	php_request_free(req);
	php_list_string_free(changed);
}

#if PHP_VERSION_ID < 50500
/* A fix for the opcache of newer versions brought these. */
# define zend_accel_hash_load_entry(bucket) (*(bucket))
# define zend_accel_hash_direct_data(entry) ((entry)->indirect ? NULL : (entry)->data)
#endif

void exports_php_scripts(php_list_string_t *ret)
{
	memset(ret, 0, sizeof(*ret));
	if (!ZCG(enabled) || !accel_startup_ok || !accel_shared_globals) {
		return;
	}
	zend_accel_hash *hash = &ZCSG(hash);
	ret->ptr = calloc(hash->num_direct_entries + 1, sizeof(*ret->ptr));
	for (uint32_t i = 0; i < hash->max_num_entries; i++) {
		for (zend_accel_hash_entry *e = zend_accel_hash_load_entry(&hash->hash_table[i]); e; e = e->next) {
			zend_persistent_script *script = zend_accel_hash_direct_data(e);
			if (script && ret->len < hash->num_direct_entries) {
#if PHP_VERSION_ID < 70000
				php_string_dup_n(&ret->ptr[ret->len++], script->full_path, script->full_path_len);
#else
# if PHP_VERSION_ID < 70100
				zend_string *name = script->full_path;
# else
				zend_string *name = script->script.filename;
# endif
				php_string_dup_n(&ret->ptr[ret->len++], ZSTR_VAL(name), ZSTR_LEN(name));
#endif
			}
		}
	}
}

void exports_php_seal(void)
{
	/* Host handles do not survive a snapshot. libc opens them again on demand. */
	__wasilibc_reset_preopens();
	/* The environment is empty until now. Real requests read their own. */
	__wasilibc_deinitialize_environ();
#if PHP_VERSION_ID < 80200
	/* All random numbers that need not be secure come from this, and every request starts with
	 * what is in the snapshot. Newer versions forget it after each request. */
	lcg_globals.seeded = 0;
#endif
#if PHP_VERSION_ID < 70100
	/* These were meant to have one seed for the life of a process. */
	BG(rand_is_seeded) = 0;
	BG(mt_rand_is_seeded) = 0;
#endif
	resumed = false;
}
