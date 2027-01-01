/* What pdo_mysql.c takes from newer versions of PHP, for older ones. In 8.1 PDO changed its
 * contract with the drivers. The driver is written for the new one, and the old methods at its
 * end translate. */
#ifndef PDO_COMPAT_H
#define PDO_COMPAT_H

#if PHP_VERSION_ID < 70000
# include "pdo_compat5.h"
#else
typedef size_t sql_len_t, text_len_t, id_len_t, column_len_t;
# define METHODS const
# define SET_COLUMN_NAME(column, string) ((column)->name = (string))
# define FREE_COLUMN_NAME(column) zend_string_release((column)->name)
# define PARAM_VALUE(param) (&(param)->parameter)
# define STRING_BYTES_P(z) bytes_of(Z_STR_P(z))
#endif

#if PHP_VERSION_ID >= 70000 && PHP_VERSION_ID < 70100
# define OBJ_FLAGS(object) GC_FLAGS(object)
#endif
#if PHP_VERSION_ID < 70100
static inline void pdo_throw_exception(unsigned int code, char *message, pdo_error_type *state)
{
	zend_throw_exception_ex(php_pdo_get_exception(), code, "SQLSTATE[%s] [%u] %s", *state, code, message);
}
#endif

#if PHP_VERSION_ID < 80000
# include "ext/pdo/php_pdo_int.h"
# if PHP_VERSION_ID >= 70000
#  include "ext/standard/php_smart_string.h"
# endif
# define ZVAL_STRINGL_FAST ZVAL_STRINGL
typedef int zend_result;
#endif

#if PHP_VERSION_ID >= 70000 && PHP_VERSION_ID < 80000
static inline zend_string *zend_string_concat3(const char *a, size_t a_len, const char *b, size_t b_len, const char *c, size_t c_len)
{
	zend_string *s = zend_string_safe_alloc(1, a_len + b_len, c_len, 0);
	memcpy(ZSTR_VAL(s), a, a_len);
	memcpy(ZSTR_VAL(s) + a_len, b, b_len);
	memcpy(ZSTR_VAL(s) + a_len + b_len, c, c_len);
	ZSTR_VAL(s)[ZSTR_LEN(s)] = 0;
	return s;
}
#endif

#if PHP_VERSION_ID < 80000
# define zend_string_concat2(a, a_len, b, b_len) zend_string_concat3(a, a_len, b, b_len, "", 0)

/* A statement that runs again can have other columns than the first time, say after an ALTER
 * TABLE. PDO only asks for their description once. */
static inline void php_pdo_stmt_set_column_count(pdo_stmt_t *stmt, int count)
{
	if (stmt->columns && count != stmt->column_count) {
		for (int i = 0; i < stmt->column_count; i++) {
			if (stmt->columns[i].name) {
				FREE_COLUMN_NAME(&stmt->columns[i]);
			}
		}
		efree(stmt->columns);
		stmt->columns = NULL;
		stmt->column_count = count;
		if (count) {
			pdo_stmt_describe_columns(stmt);
		}
	}
	stmt->column_count = count;
}
#endif

#if PHP_VERSION_ID < 80100
static inline bool pdo_get_bool_param(bool *value, zval *from)
{
	*value = zval_get_long(from) != 0;
	return true;
}
static inline bool pdo_get_long_param(zend_long *value, zval *from)
{
	*value = zval_get_long(from);
	return true;
}
static inline zend_string *zend_u64_to_str(uint64_t n)
{
	return strpprintf(0, "%" PRIu64, n);
}
static inline int phox_parse_params(pdo_stmt_t *stmt, zend_string *sql, zend_string **rewritten)
{
	char *out = NULL;
	text_len_t len = 0;
	int result = pdo_parse_params(stmt, ZSTR_VAL(sql), ZSTR_LEN(sql), &out, &len);
	if (out) {
		*rewritten = zend_string_init(out, len, 0);
		efree(out);
	}
	return result;
}
# define pdo_parse_params phox_parse_params
#endif

#if PHP_VERSION_ID >= 70000 && PHP_VERSION_ID < 80500
/* At the end of a request PHP may free the connection before its statements. */
static inline bool php_pdo_stmt_valid_db_obj_handle(const pdo_stmt_t *stmt)
{
	return !Z_ISUNDEF(stmt->database_object_handle)
		&& IS_OBJ_VALID(EG(objects_store).object_buckets[Z_OBJ_HANDLE(stmt->database_object_handle)])
		&& !(OBJ_FLAGS(Z_OBJ(stmt->database_object_handle)) & IS_OBJ_FREE_CALLED);
}
#endif
#endif
