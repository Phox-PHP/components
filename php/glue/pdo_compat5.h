/* The same for PHP 5, where a string is a char * with an int for its length, and a zval lives on the
 * heap. The driver keeps its zvals in arrays, like in PHP 7, and copies what it hands out. */
#include "ext/standard/php_smart_str.h"

typedef long long zend_long; /* php/long64.py */
typedef zend_long sql_len_t;
typedef int text_len_t;
typedef unsigned int id_len_t;
typedef zend_ulong column_len_t;
#define METHODS

/* ---- strings, for as long as the driver works with them ---- */

typedef struct {
	size_t len;
	char val[1];
} zend_string;
#define ZSTR_VAL(s) ((s)->val)
#define ZSTR_LEN(s) ((s)->len)
#define ZSTR_EMPTY_ALLOC() zend_string_init("", 0, 0)
#define zend_string_release(s) efree(s)

static inline zend_string *zend_string_concat3(const char *a, size_t a_len, const char *b, size_t b_len, const char *c, size_t c_len)
{
	zend_string *s = safe_emalloc(1, a_len + b_len, c_len + sizeof(*s));
	memcpy(s->val, a, a_len);
	memcpy(s->val + a_len, b, b_len);
	memcpy(s->val + a_len + b_len, c, c_len);
	s->len = a_len + b_len + c_len;
	s->val[s->len] = 0;
	return s;
}

static inline zend_string *zend_string_init(const char *text, size_t len, int persistent)
{
	return zend_string_concat3(text, len, "", 0, "", 0);
}

static inline zend_string *strpprintf(size_t max, const char *format, ...)
{
	char *text;
	va_list args;

	va_start(args, format);
	int len = vspprintf(&text, max, format, args);
	va_end(args);
	zend_string *s = zend_string_init(text, len, 0);
	efree(text);
	return s;
}

static inline zend_string *phox_attr_strval(zval *options, int attr, zend_string *none)
{
	zval **value;

	if (!options || zend_hash_index_find(Z_ARRVAL_P(options), attr, (void **) &value) == FAILURE) {
		return none;
	}
	zval text = **value;
	zval_copy_ctor(&text);
	convert_to_string(&text);
	zend_string *s = zend_string_init(Z_STRVAL(text), Z_STRLEN(text), 0);
	zval_dtor(&text);
	return s;
}
#define pdo_attr_strval phox_attr_strval

static inline void set_column_name(struct pdo_column_data *column, zend_string *s)
{
	column->name = estrndup(ZSTR_VAL(s), ZSTR_LEN(s));
	column->namelen = ZSTR_LEN(s);
	zend_string_release(s);
}
#define SET_COLUMN_NAME(column, string) set_column_name(column, string)
#define FREE_COLUMN_NAME(column) efree((column)->name)

/* ---- values ---- */

#define IS_TRUE IS_BOOL
#define IS_FALSE 255 /* IS_TRUE is both */
#define ZVAL_DEREF(z)
#define PARAM_VALUE(param) ((param)->parameter)
#define STRING_BYTES_P(z) ((bytes_t) { (uint8_t *) Z_STRVAL_P(z), Z_STRLEN_P(z) })

static inline void zval_set_string(zval *z, const char *text, size_t len)
{
	Z_STRVAL_P(z) = estrndup(text, len);
	Z_STRLEN_P(z) = len;
	Z_TYPE_P(z) = IS_STRING;
}
#undef ZVAL_STRINGL
#undef ZVAL_STRING
#define ZVAL_STRINGL(z, text, len) zval_set_string(z, text, len)
#define ZVAL_STRING(z, text) zval_set_string(z, text, strlen(text))

static inline void ZVAL_STR(zval *z, zend_string *s)
{
	zval_set_string(z, ZSTR_VAL(s), ZSTR_LEN(s));
	zend_string_release(s);
}

static inline void ZVAL_COPY(zval *to, const zval *from)
{
	*to = *from;
	INIT_PZVAL(to);
	zval_copy_ctor(to);
}

static inline zend_long zval_get_long(const zval *z)
{
	zval number;

	ZVAL_COPY(&number, z);
	convert_to_long(&number);
	return Z_LVAL(number);
}

/* What is in the driver's arrays has no other owner. */
#undef zval_ptr_dtor
#define zval_ptr_dtor(z) zval_dtor(z)
#define zval_ptr_dtor_nogc(z) zval_dtor(z)

static inline zval *zval_to_heap(const zval *from)
{
	zval *z;

	ALLOC_ZVAL(z);
	*z = *from;
	INIT_PZVAL(z);
	return z;
}

#undef add_assoc_zval
#undef add_assoc_string
#undef add_assoc_stringl
#define add_assoc_zval(array, key, z) add_assoc_zval_ex(array, key, strlen(key) + 1, zval_to_heap(z))
#define add_assoc_string(array, key, text) add_assoc_string_ex(array, key, strlen(key) + 1, (char *) (text), 1)
#define add_assoc_stringl(array, key, text, len) add_assoc_stringl_ex(array, key, strlen(key) + 1, text, len, 1)
#define add_next_index_string(array, text) add_next_index_string(array, text, 1)

/* ---- PDO ---- */

/* At the end of a request PHP may free the connection before its statements. */
static inline bool php_pdo_stmt_valid_db_obj_handle(const pdo_stmt_t *stmt)
{
	zend_object_handle handle = Z_OBJ_HANDLE(stmt->database_object_handle);

	return Z_TYPE(stmt->database_object_handle) == IS_OBJECT && EG(objects_store).object_buckets
		&& handle < EG(objects_store).top && EG(objects_store).object_buckets[handle].valid;
}
