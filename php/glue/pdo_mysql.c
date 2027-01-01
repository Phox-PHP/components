/* PDO's MySQL driver, without MySQL: it fills in the contract of php_pdo_driver.h, and every
 * call goes through the `database` interface to the host. The protocol, the password and the
 * connection itself are out there.
 *
 * It behaves like the original (ext/pdo_mysql with mysqlnd) down to the error messages, as apps
 * depend on them. Differences are marked with "phox:". */
#include "php.h"
#include "ext/standard/info.h"
#include "ext/pdo/php_pdo.h"
#include "ext/pdo/php_pdo_driver.h"
#include "zend_exceptions.h"
#include "bindings/php.h"
#include "pdo_compat.h"

/* In the order that mysqlnd gives them, as the numbers are public. */
#define PDO_USE_MYSQLND 1
enum {
	PDO_MYSQL_ATTR_USE_BUFFERED_QUERY = PDO_ATTR_DRIVER_SPECIFIC,
	PDO_MYSQL_ATTR_LOCAL_INFILE,
	PDO_MYSQL_ATTR_INIT_COMMAND,
	PDO_MYSQL_ATTR_COMPRESS,
#if PHP_VERSION_ID < 80500
	PDO_MYSQL_ATTR_DIRECT_QUERY,
#endif
	PDO_MYSQL_ATTR_FOUND_ROWS,
	PDO_MYSQL_ATTR_IGNORE_SPACE,
	PDO_MYSQL_ATTR_SSL_KEY,
	PDO_MYSQL_ATTR_SSL_CERT,
	PDO_MYSQL_ATTR_SSL_CA,
	PDO_MYSQL_ATTR_SSL_CAPATH,
	PDO_MYSQL_ATTR_SSL_CIPHER,
	PDO_MYSQL_ATTR_SERVER_PUBLIC_KEY,
	PDO_MYSQL_ATTR_MULTI_STATEMENTS,
	PDO_MYSQL_ATTR_SSL_VERIFY_SERVER_CERT,
#if PHP_VERSION_ID >= 80100
	PDO_MYSQL_ATTR_LOCAL_INFILE_DIRECTORY,
#endif
};
#if PHP_VERSION_ID >= 80400
# include "ext/pdo_mysql/pdo_mysql_arginfo.h"
#endif

/* Apps look for "mysqlnd" in here to find out what the driver can do. */
#define CLIENT_VERSION "mysqlnd " PHP_VERSION

#if PHP_VERSION_ID >= 80400
extern int pdo_mysql_scanner(pdo_scanner_t *s); /* ext/pdo_mysql/mysql_sql_parser.c */
#endif

#if PHP_VERSION_ID >= 80500
# define ATTRIBUTE(name) "Pdo\\Mysql::ATTR_" name
#else
# define ATTRIBUTE(name) "PDO::MYSQL_ATTR_" name
#endif

typedef phox_php_database_bytes_t bytes_t;
typedef phox_php_database_error_t error_t;
typedef phox_php_database_outcome_t outcome_t;
typedef phox_php_database_option_outcome_t option_outcome_t;
typedef phox_php_database_page_t page_t;
#define DB(name) phox_php_database_method_connection_##name
#define CONN(H) phox_php_database_borrow_connection((H)->conn)

typedef struct {
	uint32_t code;
	char *message;
} failure;

struct statement;

typedef struct {
	phox_php_database_own_connection_t conn;
	bool open;
	/* The connection does one thing at a time. This is whose results are left, if any, and
	 * whether those begin with rows. */
	struct statement *owner;
	bool unread;
	bool buffered, emulate_prepare, native_numbers, national_strings, fetch_table_names;
	uint64_t insert_id;
	char *name;
	failure failure;
} connection;

typedef struct rows {
	struct rows *next;
	page_t page;
} rows;

typedef struct statement {
	connection *H;
	failure failure;
	/* Only if the server prepared it. Otherwise PDO puts the values into the SQL. */
	bool prepared;
	uint32_t id;
	uint32_t num_params;
	zval *params;
	/* The current result, if it has rows. */
	phox_php_database_list_column_t columns;
	rows *first, *last;
	size_t next_cell, next_text;
	bool complete;
	zval *row;
	/* All results were asked for. */
	bool done;
#if PHP_VERSION_ID < 70000
	zval *handed_out;
#endif
} statement;

/* ---- errors ---- */

static uint32_t fail(pdo_dbh_t *dbh, pdo_stmt_t *stmt, error_t *e)
{
	connection *H = dbh->driver_data;
	failure *f = stmt ? &((statement *) stmt->driver_data)->failure : &H->failure;
	pdo_error_type *state = stmt ? &stmt->error_code : &dbh->error_code;
	const char *message = (const char *) e->message.ptr;
	size_t len = e->message.len;

	if (e->code == 2014) {
		message = H->unread || PHP_VERSION_ID < 80000
			? "Cannot execute queries while other unbuffered queries are active.  "
			  "Consider using PDOStatement::fetchAll().  Alternatively, if your code "
			  "is only ever going to run against mysql, you may enable query "
			  "buffering by setting the " ATTRIBUTE("USE_BUFFERED_QUERY") " attribute."
			: "Cannot execute queries while there are pending result sets. "
			  "Consider unsetting the previous PDOStatement or calling "
			  "PDOStatement::closeCursor()";
		len = strlen(message);
	}
	if (f->message) {
		pefree(f->message, dbh->is_persistent);
	}
	f->code = e->code;
	f->message = pestrndup(message, len, dbh->is_persistent);
	snprintf(*state, sizeof(*state), "%.*s", (int) e->sqlstate.len, (const char *) e->sqlstate.ptr);
	phox_php_database_error_free(e);

	if (!dbh->methods) { /* still connecting */
		pdo_throw_exception(f->code, f->message, state);
	}
	return f->code;
}

/* An error that does not come from the server. */
static uint32_t refuse(pdo_dbh_t *dbh, pdo_stmt_t *stmt, uint32_t code, const char *message)
{
	error_t e = { .code = code };

	php_string_dup(&e.sqlstate, "HY000");
	e.message.len = strlen(message);
	e.message.ptr = (uint8_t *) strdup(message);
	return fail(dbh, stmt, &e);
}

static void no_failure(pdo_dbh_t *dbh, failure *f)
{
	if (f->message) {
		pefree(f->message, dbh->is_persistent);
	}
	f->message = NULL;
	f->code = 0;
}

/* ---- results ---- */

static bytes_t bytes_of(const zend_string *s)
{
	return (bytes_t) { (uint8_t *) ZSTR_VAL(s), ZSTR_LEN(s) };
}

static void began(connection *H, statement *S, const outcome_t *o)
{
	H->owner = S;
	H->unread = o->tag == PHOX_PHP_DATABASE_OUTCOME_ROWS;
	H->insert_id = H->unread ? 0 : o->val.done.insert_id;
}

/* Throw away everything that the server still wants to send. */
static bool drain(connection *H, error_t *e)
{
	option_outcome_t next;
	bool ok = true;

	while (ok) {
		if (H->unread) {
			H->unread = false;
			ok = DB(skip)(CONN(H), e);
		} else if ((ok = DB(next_result)(CONN(H), &next, e))) {
			if (!next.is_some) {
				break;
			}
			began(H, H->owner, &next.val);
			phox_php_database_outcome_free(&next.val);
		}
	}
	H->owner = NULL;
	return ok;
}

static bool owns_results(pdo_stmt_t *stmt)
{
	statement *S = stmt->driver_data;
	/* At the end of a request PHP may free the connection first. */
	return php_pdo_stmt_valid_db_obj_handle(stmt) && S->H->open && S->H->owner == S;
}

static void free_page(statement *S)
{
	rows *r = S->first;
	S->first = r->next;
	S->next_cell = S->next_text = 0;
	phox_php_database_page_free(&r->page);
	free(r);
}

static void free_row(statement *S)
{
	if (S->row) {
		for (size_t i = 0; i < S->columns.len; i++) {
			zval_ptr_dtor_nogc(&S->row[i]);
		}
		efree(S->row);
		S->row = NULL;
	}
}

/* Let go of the current result, but not of those after it. */
static void free_result(pdo_stmt_t *stmt)
{
	statement *S = stmt->driver_data;
	error_t e;

	if (owns_results(stmt) && S->H->unread) {
		S->H->unread = false;
		if (!DB(skip)(CONN(S->H), &e)) {
			phox_php_database_error_free(&e);
		}
	}
	free_row(S);
	while (S->first) {
		free_page(S);
	}
	phox_php_database_list_column_free(&S->columns);
	S->columns.len = 0;
}

static bool fetch_page(pdo_stmt_t *stmt)
{
	statement *S = stmt->driver_data;
	error_t e;
	rows *r = calloc(1, sizeof(*r));

	if (!r) {
		abort();
	}
	/* Older versions always get text, unless the server prepared the statement. */
	bool native_numbers = PHP_VERSION_ID >= 80100 ? S->H->native_numbers : S->prepared;
	if (!DB(fetch)(CONN(S->H), native_numbers, &r->page, &e)) {
		free(r);
		S->complete = true;
		S->H->unread = false;
		fail(stmt->dbh, stmt, &e);
		return false;
	}
	S->complete = r->page.last;
	S->H->unread = !r->page.last;
	if (S->first) {
		S->last->next = r;
	} else {
		S->first = r;
	}
	S->last = r;
	return true;
}

static bool take_outcome(pdo_stmt_t *stmt, outcome_t *o)
{
	statement *S = stmt->driver_data;
	size_t cells = 0;

	began(S->H, S, o);
	if (o->tag == PHOX_PHP_DATABASE_OUTCOME_DONE) {
		php_pdo_stmt_set_column_count(stmt, 0);
		stmt->row_count = (zend_long) o->val.done.affected;
		return true;
	}
	S->columns = o->val.rows;
	S->complete = false;
	stmt->row_count = 0;
	php_pdo_stmt_set_column_count(stmt, (int) S->columns.len);
	if (S->H->buffered) {
		while (!S->complete) {
			if (!fetch_page(stmt)) {
				return false;
			}
			cells += S->last->page.cells.len;
		}
		stmt->row_count = (zend_long) (cells / S->columns.len);
	}
	return true;
}

/* ---- statements ---- */

static int stmt_dtor(pdo_stmt_t *stmt)
{
	statement *S = stmt->driver_data;
	error_t e;

	free_result(stmt);
	if (owns_results(stmt) && (S->done || !drain(S->H, &e))) {
		if (!S->done) {
			phox_php_database_error_free(&e);
		}
		S->H->owner = NULL;
	}
	if (S->prepared && php_pdo_stmt_valid_db_obj_handle(stmt) && S->H->open) {
		DB(close_statement)(CONN(S->H), S->id);
	}
	if (S->params) {
		for (uint32_t i = 0; i < S->num_params; i++) {
			zval_ptr_dtor(&S->params[i]);
		}
		efree(S->params);
	}
	no_failure(stmt->dbh, &S->failure);
	efree(S);
	return 1;
}

static int stmt_execute(pdo_stmt_t *stmt)
{
	statement *S = stmt->driver_data;
	connection *H = S->H;
	outcome_t o;
	error_t e;
	bool ok;

	free_result(stmt);
	S->done = false;
	if (S->prepared) {
		if (PHP_VERSION_ID < 80100 && !stmt->bound_params && S->num_params) {
			refuse(stmt->dbh, stmt, 2031, "No data supplied for parameters in prepared statement");
			return 0;
		}
		if ((stmt->bound_params ? zend_hash_num_elements(stmt->bound_params) : 0) < S->num_params) {
			strcpy(stmt->error_code, "HY093");
			return 0;
		}
		phox_php_database_list_value_t list = { NULL, S->num_params };
		list.ptr = safe_emalloc(MAX(S->num_params, 1), sizeof(*list.ptr), 0);
		for (uint32_t i = 0; i < S->num_params; i++) {
			phox_php_database_value_t *v = &list.ptr[i];
			zval *z = &S->params[i];
			switch (Z_TYPE_P(z)) {
				case IS_STRING:
					v->tag = PHOX_PHP_DATABASE_VALUE_TEXT;
					v->val.text = STRING_BYTES_P(z);
					break;
				case IS_DOUBLE:
					v->tag = PHOX_PHP_DATABASE_VALUE_FLOAT;
					v->val.float_ = Z_DVAL_P(z);
					break;
				case IS_LONG:
				case IS_TRUE:
				case IS_FALSE:
					v->tag = PHOX_PHP_DATABASE_VALUE_INT;
					v->val.int_ = zval_get_long(z);
					break;
				default:
					v->tag = PHOX_PHP_DATABASE_VALUE_NULL;
			}
		}
		ok = DB(execute)(CONN(H), S->id, &list, &o, &e);
		efree(list.ptr);
	} else {
#if PHP_VERSION_ID >= 80100
		bytes_t sql = bytes_of(stmt->active_query_string);
#else
		bytes_t sql = { (uint8_t *) stmt->active_query_string, stmt->active_query_stringlen };
#endif
		ok = DB(query)(CONN(H), &sql, &o, &e);
	}
	if (!ok) {
		fail(stmt->dbh, stmt, &e);
		return 0;
	}
	return take_outcome(stmt, &o);
}

static int stmt_next_rowset(pdo_stmt_t *stmt)
{
	statement *S = stmt->driver_data;
	option_outcome_t next;
	error_t e;

	free_result(stmt);
	if (S->H->owner == S && !DB(next_result)(CONN(S->H), &next, &e)) {
		fail(stmt->dbh, stmt, &e);
	} else if (S->H->owner == S && next.is_some) {
		bool ok = take_outcome(stmt, &next.val);
		/* A CALL ends with a result of its own. Older versions keep that to themselves. */
		if (PHP_VERSION_ID >= 80000 || !S->prepared || next.val.tag == PHOX_PHP_DATABASE_OUTCOME_ROWS) {
			return ok;
		}
	}
	S->done = true;
	return 0;
}

static int stmt_cursor_closer(pdo_stmt_t *stmt)
{
	statement *S = stmt->driver_data;
	error_t e;

	S->done = true;
	free_result(stmt);
	if (S->H->owner == S && !drain(S->H, &e)) {
		fail(stmt->dbh, stmt, &e);
		return 0;
	}
	return 1;
}

static int stmt_fetch(pdo_stmt_t *stmt, enum pdo_fetch_orientation ori, zend_long offset)
{
	statement *S = stmt->driver_data;

	if (!S->columns.len) {
		return 0;
	}
	while (!S->first || S->next_cell == S->first->page.cells.len) {
		if (S->first) {
			free_page(S);
		} else if (S->complete || !fetch_page(stmt)) {
			return 0;
		}
	}
	free_row(S);
	S->row = safe_emalloc(S->columns.len, sizeof(zval), 0);
	const page_t *page = &S->first->page;
	for (size_t i = 0; i < S->columns.len; i++) {
		const phox_php_database_cell_t *cell = &page->cells.ptr[S->next_cell++];
		zval *z = &S->row[i];
		switch (cell->tag) {
			case PHOX_PHP_DATABASE_CELL_INT:
				ZVAL_LONG(z, cell->val.int_);
				break;
			case PHOX_PHP_DATABASE_CELL_FLOAT:
				ZVAL_DOUBLE(z, cell->val.float_);
				break;
			case PHOX_PHP_DATABASE_CELL_TEXT:
				ZVAL_STRINGL_FAST(z, (const char *) page->text.ptr + S->next_text, cell->val.text);
				S->next_text += cell->val.text;
				break;
			default:
				ZVAL_NULL(z);
		}
	}
	return 1;
}

static int stmt_describe(pdo_stmt_t *stmt, int colno)
{
	statement *S = stmt->driver_data;
	struct pdo_column_data *cols = stmt->columns;

	if (colno >= (int) S->columns.len) {
		return 0;
	}
	if (cols[0].name) {
		return 1;
	}
	for (size_t i = 0; i < S->columns.len; i++) {
		const phox_php_database_column_t *c = &S->columns.ptr[i];
		if (S->H->fetch_table_names) {
			SET_COLUMN_NAME(&cols[i], zend_string_concat3((char *) c->table.ptr, c->table.len, ".", 1, (char *) c->name.ptr, c->name.len));
		} else {
			SET_COLUMN_NAME(&cols[i], zend_string_init((char *) c->name.ptr, c->name.len, 0));
		}
		cols[i].precision = c->decimals;
		cols[i].maxlen = c->length;
#if PHP_VERSION_ID < 80100
		cols[i].param_type = S->prepared ? PDO_PARAM_ZVAL : PDO_PARAM_STR;
#endif
	}
	return 1;
}

#if PHP_VERSION_ID >= 80100
static int stmt_get_col(pdo_stmt_t *stmt, int colno, zval *result, enum pdo_param_type *type)
{
	statement *S = stmt->driver_data;

	if (!S->row || colno >= (int) S->columns.len) {
		return 0;
	}
	ZVAL_COPY(result, &S->row[colno]);
	return 1;
}
#else
/* stmt_describe() has told PDO whether it gets a zval or the bytes of a string. */
static int stmt_get_col(pdo_stmt_t *stmt, int colno, char **ptr, column_len_t *len, int *caller_frees)
{
	statement *S = stmt->driver_data;

	if (!S->row || colno >= (int) S->columns.len) {
		return 0;
	}
	zval *z = &S->row[colno];
	if (S->prepared) {
#if PHP_VERSION_ID < 70000
		ALLOC_ZVAL(S->handed_out);
		ZVAL_COPY(S->handed_out, z);
		*ptr = (char *) &S->handed_out;
#else
		Z_TRY_ADDREF_P(z);
		*ptr = (char *) z;
#endif
		*len = sizeof(*z);
	} else if (Z_TYPE_P(z) == IS_STRING) {
		*ptr = Z_STRVAL_P(z);
		*len = Z_STRLEN_P(z);
	}
	return 1;
}
#endif

static int stmt_param_hook(pdo_stmt_t *stmt, struct pdo_bound_param_data *param, enum pdo_param_event event)
{
	statement *S = stmt->driver_data;

	if (!S->prepared || !param->is_param) {
		return 1;
	}
	if (event == PDO_PARAM_EVT_ALLOC) {
		if (param->paramno < 0 || param->paramno >= (zend_long) S->num_params) {
			strcpy(stmt->error_code, "HY093");
			return 0;
		}
		return 1;
	}
	if (event != PDO_PARAM_EVT_EXEC_PRE) {
		return 1;
	}

	zval *value = PARAM_VALUE(param), *bound = &S->params[param->paramno];
	enum pdo_param_type type = PDO_PARAM_TYPE(param->param_type);
	ZVAL_DEREF(value);
	if (type == PDO_PARAM_NULL || Z_TYPE_P(value) == IS_NULL) {
		zval_ptr_dtor(bound);
		ZVAL_NULL(bound);
		return 1;
	}
	if (type == PDO_PARAM_STMT) {
		return 0;
	}
	if (type == PDO_PARAM_LOB && Z_TYPE_P(value) == IS_RESOURCE) {
		php_stream *stream;
#if PHP_VERSION_ID < 70000
		SEPARATE_ZVAL_IF_NOT_REF(&param->parameter);
		value = param->parameter;
		php_stream_from_zval_no_verify(stream, &value);
#else
		php_stream_from_zval_no_verify(stream, value);
#endif
		if (!stream) {
			pdo_raise_impl_error(stmt->dbh, stmt, "HY105", "Expected a stream resource");
			return 0;
		}
#if PHP_VERSION_ID < 70000
		char *text = NULL;
		size_t len = php_stream_copy_to_mem(stream, &text, PHP_STREAM_COPY_ALL, 0);
		zend_string *s = text ? zend_string_init(text, len, 0) : NULL;
		if (text) {
			efree(text);
		}
#else
		zend_string *s = php_stream_copy_to_mem(stream, PHP_STREAM_COPY_ALL, 0);
#endif
		zval_ptr_dtor(value);
		ZVAL_STR(value, s ? s : ZSTR_EMPTY_ALLOC());
	}
#if PHP_VERSION_ID < 70000
	if (Z_TYPE_P(value) > IS_BOOL && Z_TYPE_P(value) != IS_STRING) {
#else
	if (Z_TYPE_P(value) > IS_STRING) {
#endif
		return 0;
	}
	zval_ptr_dtor(bound);
	ZVAL_COPY(bound, value);
	return 1;
}

static const char *type_name(uint8_t kind)
{
	static const char *const low[] = {
		"DECIMAL", "TINY", "SHORT", "LONG", "FLOAT", "DOUBLE", "NULL", "TIMESTAMP", "LONGLONG",
		"INT24", "DATE", "TIME", "DATETIME", "YEAR", "NEWDATE", NULL, "BIT",
	};
	static const char *const high[] = {
		"JSON", "NEWDECIMAL", "ENUM", "SET", "TINY_BLOB", "MEDIUM_BLOB", "LONG_BLOB", "BLOB",
		"VAR_STRING", "STRING", "GEOMETRY",
	};
	return kind < sizeof(low) / sizeof(*low) ? low[kind]
		: kind >= 245 ? high[kind - 245]
		: kind == 242 ? "VECTOR" : NULL;
}

static int stmt_col_meta(pdo_stmt_t *stmt, zend_long colno, zval *return_value)
{
	static const struct { uint16_t bit; const char *name; } known[] = {
		{ 1, "not_null" }, { 2, "primary_key" }, { 8, "multiple_key" }, { 4, "unique_key" }, { 16, "blob" },
	};
	statement *S = stmt->driver_data;
	zval flags;

	if (colno >= (zend_long) S->columns.len) {
		return FAILURE;
	}
	const phox_php_database_column_t *c = &S->columns.ptr[colno];
	const char *type = type_name(c->kind);
	bool is_int = (c->kind >= 1 && c->kind <= 3) || c->kind == 8 || c->kind == 9 || c->kind == 13 || c->kind == 16;

	array_init(return_value);
	array_init(&flags);
	for (size_t i = 0; i < sizeof(known) / sizeof(*known); i++) {
		if (c->flags & known[i].bit) {
			add_next_index_string(&flags, known[i].name);
		}
	}
	if (type) {
		add_assoc_string(return_value, "native_type", type);
	}
	add_assoc_long(return_value, "pdo_type", is_int ? PDO_PARAM_INT : PDO_PARAM_STR);
	add_assoc_zval(return_value, "flags", &flags);
	add_assoc_stringl(return_value, "table", (char *) c->table.ptr, c->table.len);
	return SUCCESS;
}

static METHODS struct pdo_stmt_methods stmt_methods = {
	stmt_dtor,
	stmt_execute,
	stmt_fetch,
	stmt_describe,
	stmt_get_col,
	stmt_param_hook,
	NULL, /* set_attr */
	NULL, /* get_attr */
	stmt_col_meta,
	stmt_next_rowset,
	stmt_cursor_closer,
};

/* ---- connections ---- */

/* The host cleans the connection and keeps it for another request. */
static void hang_up(connection *H)
{
	if (H->open) {
		H->open = false;
		phox_php_database_connection_drop_own(H->conn);
	}
}

static void dbh_closer(pdo_dbh_t *dbh)
{
	connection *H = dbh->driver_data;

	if (H) {
		hang_up(H);
		no_failure(dbh, &H->failure);
		if (H->name) {
			pefree(H->name, dbh->is_persistent);
		}
		pefree(H, dbh->is_persistent);
		dbh->driver_data = NULL;
	}
}

static bool dbh_preparer(pdo_dbh_t *dbh, zend_string *sql, pdo_stmt_t *stmt, zval *options)
{
	connection *H = dbh->driver_data;
	statement *S = ecalloc(1, sizeof(*S));
	phox_php_database_prepared_t prepared;
	zend_string *rewritten = NULL;
	error_t e;

	S->H = H;
	stmt->driver_data = S;
	stmt->methods = &stmt_methods;
	stmt->supports_placeholders = PDO_PLACEHOLDER_NONE;
	if (H->emulate_prepare) {
		return true;
	}

	stmt->supports_placeholders = PDO_PLACEHOLDER_POSITIONAL;
	if (pdo_parse_params(stmt, sql, &rewritten) == -1) {
		strcpy(dbh->error_code, stmt->error_code);
		return false;
	}
	bytes_t text = bytes_of(rewritten ? rewritten : sql);
	bool ok = DB(prepare)(CONN(H), &text, &prepared, &e);
	if (rewritten) {
		zend_string_release(rewritten);
	}
	if (!ok && e.code == 1295) { /* "not supported in the prepared statement protocol yet" */
		phox_php_database_error_free(&e);
		stmt->supports_placeholders = PDO_PLACEHOLDER_NONE;
		return true;
	}
	if (!ok) {
		fail(dbh, NULL, &e);
		return false;
	}
	S->prepared = true;
	S->id = prepared.id;
	S->num_params = prepared.params;
	S->params = ecalloc(MAX(S->num_params, 1), sizeof(zval));
	dbh->alloc_own_columns = 1;
	return true;
}

static zend_long dbh_doer(pdo_dbh_t *dbh, const zend_string *sql)
{
	connection *H = dbh->driver_data;
	bytes_t text = bytes_of(sql);
	outcome_t o;
	error_t e;

	if (!DB(query)(CONN(H), &text, &o, &e)) {
		fail(dbh, NULL, &e);
		return -1;
	}
	began(H, NULL, &o);
	if (o.tag == PHOX_PHP_DATABASE_OUTCOME_ROWS) {
		/* exec() is not for queries. The original leaves the rows in the way, too. */
		phox_php_database_outcome_free(&o);
		return 0;
	}
	if (!drain(H, &e)) {
		fail(dbh, NULL, &e);
		return -1;
	}
	return (zend_long) o.val.done.affected;
}

static bool run(pdo_dbh_t *dbh, const char *sql)
{
	zend_string *s = zend_string_init(sql, strlen(sql), 0);
	zend_long result = dbh_doer(dbh, s);
	zend_string_release(s);
	return result >= 0;
}

static zend_string *dbh_quoter(pdo_dbh_t *dbh, const zend_string *unquoted, enum pdo_param_type type)
{
	connection *H = dbh->driver_data;
	const char *prefix = "";
	bytes_t text = bytes_of(unquoted), quoted;

	if (PHP_VERSION_ID >= 80400 && (type & PDO_PARAM_LOB) == PDO_PARAM_LOB) {
		prefix = "_binary";
#if PHP_VERSION_ID >= 70200
	} else if ((type & PDO_PARAM_STR_CHAR) != PDO_PARAM_STR_CHAR
			&& (H->national_strings || (type & PDO_PARAM_STR_NATL) == PDO_PARAM_STR_NATL)) {
		prefix = "N";
#endif
	}
	DB(quote)(CONN(H), &text, &quoted);
	zend_string *s = zend_string_concat2(prefix, strlen(prefix), (char *) quoted.ptr, quoted.len);
	phox_php_database_bytes_free(&quoted);
	return s;
}

static bool dbh_begin(pdo_dbh_t *dbh)
{
	return run(dbh, "START TRANSACTION");
}

static bool dbh_commit(pdo_dbh_t *dbh)
{
	return run(dbh, "COMMIT");
}

static bool dbh_rollback(pdo_dbh_t *dbh)
{
	return run(dbh, "ROLLBACK");
}

static bool set_autocommit(pdo_dbh_t *dbh)
{
	return run(dbh, dbh->auto_commit ? "SET AUTOCOMMIT=1" : "SET AUTOCOMMIT=0");
}

static bool dbh_set_attribute(pdo_dbh_t *dbh, zend_long attr, zval *val)
{
	connection *H = dbh->driver_data;
	bool on;

#if PHP_VERSION_ID >= 70200
	if (attr == PDO_ATTR_DEFAULT_STR_PARAM) {
		zend_long number;
		if (!pdo_get_long_param(&number, val)) {
			return false;
		}
		H->national_strings = number == PDO_PARAM_STR_NATL;
		return true;
	}
#endif

	bool *field = NULL;
	switch (attr) {
		case PDO_ATTR_AUTOCOMMIT:
#if PHP_VERSION_ID >= 80100 /* Before, PDO does this by itself. */
		case PDO_ATTR_STRINGIFY_FETCHES:
#endif
			break;
		case PDO_MYSQL_ATTR_USE_BUFFERED_QUERY:
			field = &H->buffered;
			break;
#if PHP_VERSION_ID < 80500
		case PDO_MYSQL_ATTR_DIRECT_QUERY:
#endif
		case PDO_ATTR_EMULATE_PREPARES:
			field = &H->emulate_prepare;
			break;
		case PDO_ATTR_FETCH_TABLE_NAMES:
			field = &H->fetch_table_names;
			break;
		default:
			return false;
	}
	if (!pdo_get_bool_param(&on, val)) {
		return false;
	}
	if (field) {
		*field = on;
	} else if (attr == PDO_ATTR_STRINGIFY_FETCHES) {
		H->native_numbers = !on;
	} else if (dbh->auto_commit != on) {
		dbh->auto_commit = on;
		return set_autocommit(dbh);
	}
	return true;
}

static int dbh_get_attribute(pdo_dbh_t *dbh, zend_long attr, zval *return_value)
{
	/* These were numbers once. */
#define FLAG(since, on) if (PHP_VERSION_ID >= since) { ZVAL_BOOL(return_value, on); } else { ZVAL_LONG(return_value, on); }
	connection *H = dbh->driver_data;
	php_string_t version;
	bytes_t info;
	error_t e;

	switch (attr) {
		case PDO_ATTR_CLIENT_VERSION:
			ZVAL_STRING(return_value, CLIENT_VERSION);
			break;
		case PDO_ATTR_SERVER_VERSION:
			DB(version)(CONN(H), &version);
			ZVAL_STRINGL(return_value, (char *) version.ptr, version.len);
			php_string_free(&version);
			break;
		case PDO_ATTR_CONNECTION_STATUS:
			ZVAL_STR(return_value, strpprintf(0, "%s via phox", H->name));
			break;
		case PDO_ATTR_SERVER_INFO:
			if (!DB(info)(CONN(H), &info, &e)) {
				fail(dbh, NULL, &e);
				return -1;
			}
			ZVAL_STRINGL(return_value, (char *) info.ptr, info.len);
			phox_php_database_bytes_free(&info);
			break;
		case PDO_ATTR_AUTOCOMMIT:
			FLAG(80400, dbh->auto_commit);
			break;
#if PHP_VERSION_ID >= 70200
		case PDO_ATTR_DEFAULT_STR_PARAM:
			ZVAL_LONG(return_value, H->national_strings ? PDO_PARAM_STR_NATL : PDO_PARAM_STR_CHAR);
			break;
#endif
		case PDO_MYSQL_ATTR_USE_BUFFERED_QUERY:
			FLAG(80300, H->buffered);
			break;
#if PHP_VERSION_ID < 80500
		case PDO_MYSQL_ATTR_DIRECT_QUERY:
#endif
		case PDO_ATTR_EMULATE_PREPARES:
			FLAG(80400, H->emulate_prepare);
			break;
#if PHP_VERSION_ID >= 80400
		case PDO_ATTR_FETCH_TABLE_NAMES:
			ZVAL_BOOL(return_value, H->fetch_table_names);
			break;
#endif
#if PHP_VERSION_ID >= 70400
		case PDO_MYSQL_ATTR_LOCAL_INFILE: /* phox: the host never hands files to the database */
			ZVAL_FALSE(return_value);
			break;
#endif
#if PHP_VERSION_ID >= 80100
		case PDO_MYSQL_ATTR_LOCAL_INFILE_DIRECTORY:
			ZVAL_NULL(return_value);
			break;
#endif
		default:
			return 0;
	}
	return 1;
}

static zend_string *dbh_last_id(pdo_dbh_t *dbh, const zend_string *name)
{
	return zend_u64_to_str(((connection *) dbh->driver_data)->insert_id);
}

static void dbh_fetch_error(pdo_dbh_t *dbh, pdo_stmt_t *stmt, zval *info)
{
	failure *f = stmt
		? &((statement *) stmt->driver_data)->failure
		: &((connection *) dbh->driver_data)->failure;

	if (f->code) {
		add_next_index_long(info, f->code);
		add_next_index_string(info, f->message);
	}
}

static zend_result dbh_check_liveness(pdo_dbh_t *dbh)
{
	connection *H = dbh->driver_data;
	bytes_t info;
	error_t e;

	if (!H->open) {
		return FAILURE;
	}
	if (DB(info)(CONN(H), &info, &e)) {
		phox_php_database_bytes_free(&info);
		return SUCCESS;
	}
	bool busy = e.code == 2014;
	phox_php_database_error_free(&e);
	return busy ? SUCCESS : FAILURE;
}

/* phox: a "persistent" connection ends with the request like any other. It costs nothing, as the
 * host keeps the real one. This runs for each PDO object: one reference is from PHP's list of
 * persistent things, one from the object that is going away. */
static void dbh_persistent_shutdown(pdo_dbh_t *dbh)
{
	if (dbh->refcount <= 2 && dbh->driver_data) {
		hang_up(dbh->driver_data);
	}
}

#if PHP_VERSION_ID >= 80000
static bool dbh_in_transaction(pdo_dbh_t *dbh)
{
	connection *H = dbh->driver_data;
	phox_php_database_status_t status = { 0 };

	if (H->open) {
		DB(status)(CONN(H), &status);
	}
	return status.in_transaction;
}
#endif

#if PHP_VERSION_ID < 80100
/* ---- the same methods in PDO's old contract ---- */

static int old_closer(pdo_dbh_t *dbh)
{
	dbh_closer(dbh);
	return 0;
}

static int old_preparer(pdo_dbh_t *dbh, const char *sql, sql_len_t len, pdo_stmt_t *stmt, zval *options)
{
	zend_string *s = zend_string_init(sql, len, 0);
	bool ok = dbh_preparer(dbh, s, stmt, options);
	zend_string_release(s);
	return ok;
}

static zend_long old_doer(pdo_dbh_t *dbh, const char *sql, sql_len_t len)
{
	zend_string *s = zend_string_init(sql, len, 0);
	zend_long affected = dbh_doer(dbh, s);
	zend_string_release(s);
	return affected;
}

static int old_quoter(pdo_dbh_t *dbh, const char *text, text_len_t len, char **quoted, text_len_t *quoted_len, enum pdo_param_type type)
{
	zend_string *s = zend_string_init(text, len, 0), *q = dbh_quoter(dbh, s, type);
	*quoted = estrndup(ZSTR_VAL(q), ZSTR_LEN(q));
	*quoted_len = ZSTR_LEN(q);
	zend_string_release(s);
	zend_string_release(q);
	return 1;
}

static int old_begin(pdo_dbh_t *dbh) { return dbh_begin(dbh); }
static int old_commit(pdo_dbh_t *dbh) { return dbh_commit(dbh); }
static int old_rollback(pdo_dbh_t *dbh) { return dbh_rollback(dbh); }

static int old_set_attribute(pdo_dbh_t *dbh, zend_long attr, zval *val)
{
	return dbh_set_attribute(dbh, attr, val);
}

static char *old_last_id(pdo_dbh_t *dbh, const char *name, id_len_t *len)
{
	zend_string *s = dbh_last_id(dbh, NULL);
	char *id = estrndup(ZSTR_VAL(s), *len = ZSTR_LEN(s));
	zend_string_release(s);
	return id;
}

static int old_fetch_error(pdo_dbh_t *dbh, pdo_stmt_t *stmt, zval *info)
{
	dbh_fetch_error(dbh, stmt, info);
	return 1;
}

static int old_check_liveness(pdo_dbh_t *dbh) { return dbh_check_liveness(dbh); }
# if PHP_VERSION_ID >= 80000
static int old_in_transaction(pdo_dbh_t *dbh) { return dbh_in_transaction(dbh); }
# else
/* PDO keeps track of transactions by itself. */
#  define old_in_transaction NULL
# endif

static METHODS struct pdo_dbh_methods dbh_methods = {
	old_closer,
	old_preparer,
	old_doer,
	old_quoter,
	old_begin,
	old_commit,
	old_rollback,
	old_set_attribute,
	old_last_id,
	old_fetch_error,
	dbh_get_attribute,
	old_check_liveness,
	NULL, /* get_driver_methods */
	dbh_persistent_shutdown,
#if PHP_VERSION_ID >= 50400
	old_in_transaction,
#endif
};
#else
static METHODS struct pdo_dbh_methods dbh_methods = {
	dbh_closer,
	dbh_preparer,
	dbh_doer,
	dbh_quoter,
	dbh_begin,
	dbh_commit,
	dbh_rollback,
	dbh_set_attribute,
	dbh_last_id,
	dbh_fetch_error,
	dbh_get_attribute,
	dbh_check_liveness,
	NULL, /* get_driver_methods */
	dbh_persistent_shutdown,
	dbh_in_transaction,
	NULL, /* get_gc */
#if PHP_VERSION_ID >= 80400
	pdo_mysql_scanner,
#endif
};
#endif

static phox_php_database_option_bytes_t optional(const char *s)
{
	bool is_some = s && *s;
	return (phox_php_database_option_bytes_t) { is_some, { (uint8_t *) s, is_some ? strlen(s) : 0 } };
}

static bool connect_to(pdo_dbh_t *dbh, zval *options, const char *name, const char *user, const char *database, const char *charset)
{
	connection *H = dbh->driver_data;
	error_t e;

	for (zend_long attr = PDO_MYSQL_ATTR_SSL_KEY; attr <= PDO_MYSQL_ATTR_SSL_CIPHER; attr++) {
		zend_string *s = pdo_attr_strval(options, attr, NULL);
		if (s) {
			zend_string_release(s);
			/* phox: PHP cannot encrypt a connection it does not have. Do not let it believe so. */
			refuse(dbh, NULL, 2026, "The host sets up encryption, not " ATTRIBUTE("SSL_*"));
			return false;
		}
	}

	phox_php_database_options_t o = {
		.user = optional(user),
		.database = optional(database),
		.charset = optional(charset),
		.found_rows = pdo_attr_lval(options, PDO_MYSQL_ATTR_FOUND_ROWS, 0) != 0,
		.multi_statements = pdo_attr_lval(options, PDO_MYSQL_ATTR_MULTI_STATEMENTS, 1) != 0,
	};
	bytes_t target = { (uint8_t *) name, strlen(name) };
	if (!phox_php_database_static_connection_open(&target, &o, &H->conn, &e)) {
		fail(dbh, NULL, &e);
		return false;
	}
	H->open = true;
	H->name = pestrdup(name, dbh->is_persistent);

	if (!dbh->auto_commit && !set_autocommit(dbh)) {
		return false;
	}
	if (pdo_attr_lval(options, PDO_MYSQL_ATTR_IGNORE_SPACE, 0)
			&& !run(dbh, "SET SESSION sql_mode=CONCAT(@@sql_mode, ',IGNORE_SPACE')")) {
		return false;
	}
	zend_string *init = pdo_attr_strval(options, PDO_MYSQL_ATTR_INIT_COMMAND, NULL);
	if (init) {
		bool ok = dbh_doer(dbh, init) >= 0;
		zend_string_release(init);
		if (ok && !drain(H, &e)) {
			fail(dbh, NULL, &e);
			ok = false;
		}
		return ok;
	}
	return true;
}

static int handle_factory(pdo_dbh_t *dbh, zval *options)
{
	/* phox: `host` is the name of a grant. What else there is to know about it, the host knows. */
	struct pdo_data_src_parser vars[] = {
		{ "host", "localhost", 0 },
		{ "dbname", NULL, 0 },
		{ "charset", NULL, 0 },
		{ "user", NULL, 0 },
		{ "password", NULL, 0 },
		{ "port", NULL, 0 },
		{ "unix_socket", NULL, 0 },
	};
	const size_t count = sizeof(vars) / sizeof(*vars);
	connection *H = pecalloc(1, sizeof(*H), dbh->is_persistent);

	php_pdo_parse_data_source(dbh->data_source, dbh->data_source_len, vars, count);
	dbh->driver_data = H;
#if PHP_VERSION_ID >= 70200
	dbh->skip_param_evt =
		1 << PDO_PARAM_EVT_FREE | 1 << PDO_PARAM_EVT_EXEC_POST | 1 << PDO_PARAM_EVT_FETCH_PRE |
		1 << PDO_PARAM_EVT_FETCH_POST | 1 << PDO_PARAM_EVT_NORMALIZE;
	H->national_strings = pdo_attr_lval(options, PDO_ATTR_DEFAULT_STR_PARAM, 0) == PDO_PARAM_STR_NATL;
#endif
	dbh->alloc_own_columns = 1;
	dbh->max_escaped_char_length = 2;
	H->buffered = pdo_attr_lval(options, PDO_MYSQL_ATTR_USE_BUFFERED_QUERY, 1) != 0;
	H->emulate_prepare = pdo_attr_lval(options, PDO_ATTR_EMULATE_PREPARES, 1) != 0;
	H->native_numbers = !pdo_attr_lval(options, PDO_ATTR_STRINGIFY_FETCHES, dbh->stringify);

	const char *user = dbh->username ? dbh->username : vars[3].optval;
	bool ok = connect_to(dbh, options, vars[0].optval, user, vars[1].optval, vars[2].optval);
	for (size_t i = 0; i < count; i++) {
		if (vars[i].freeme) {
			efree(vars[i].optval);
		}
	}
	dbh->methods = &dbh_methods;
	return ok;
}

static METHODS pdo_driver_t driver = { PDO_DRIVER_HEADER(mysql), handle_factory };

/* ---- the extension ---- */

#if PHP_VERSION_ID >= 80400
PHP_METHOD(Pdo_Mysql, getWarningCount)
{
	pdo_dbh_t *dbh;
	phox_php_database_status_t status;

	ZEND_PARSE_PARAMETERS_NONE();
	dbh = Z_PDO_DBH_P(ZEND_THIS);
	PDO_CONSTRUCT_CHECK;
	DB(status)(CONN((connection *) dbh->driver_data), &status);
	RETURN_LONG(status.warnings);
}
#endif

static PHP_MINIT_FUNCTION(pdo_mysql)
{
#if PHP_VERSION_ID >= 80500
# define ALIAS(name, value) REGISTER_PDO_CLASS_CONST_LONG_DEPRECATED_ALIAS_85(name, "MYSQL_", "Pdo\\Mysql::", value)
# define PDO_MYSQL_ATTR_DIRECT_QUERY PDO_ATTR_EMULATE_PREPARES
#else
# define ALIAS(name, value) REGISTER_PDO_CLASS_CONST_LONG("MYSQL_" name, (zend_long) value)
#endif
	ALIAS("ATTR_USE_BUFFERED_QUERY", PDO_MYSQL_ATTR_USE_BUFFERED_QUERY);
	ALIAS("ATTR_LOCAL_INFILE", PDO_MYSQL_ATTR_LOCAL_INFILE);
	ALIAS("ATTR_INIT_COMMAND", PDO_MYSQL_ATTR_INIT_COMMAND);
	ALIAS("ATTR_COMPRESS", PDO_MYSQL_ATTR_COMPRESS);
	ALIAS("ATTR_DIRECT_QUERY", PDO_MYSQL_ATTR_DIRECT_QUERY);
	ALIAS("ATTR_FOUND_ROWS", PDO_MYSQL_ATTR_FOUND_ROWS);
	ALIAS("ATTR_IGNORE_SPACE", PDO_MYSQL_ATTR_IGNORE_SPACE);
	ALIAS("ATTR_SSL_KEY", PDO_MYSQL_ATTR_SSL_KEY);
	ALIAS("ATTR_SSL_CERT", PDO_MYSQL_ATTR_SSL_CERT);
	ALIAS("ATTR_SSL_CA", PDO_MYSQL_ATTR_SSL_CA);
	ALIAS("ATTR_SSL_CAPATH", PDO_MYSQL_ATTR_SSL_CAPATH);
	ALIAS("ATTR_SSL_CIPHER", PDO_MYSQL_ATTR_SSL_CIPHER);
	ALIAS("ATTR_SERVER_PUBLIC_KEY", PDO_MYSQL_ATTR_SERVER_PUBLIC_KEY);
	ALIAS("ATTR_MULTI_STATEMENTS", PDO_MYSQL_ATTR_MULTI_STATEMENTS);
	ALIAS("ATTR_SSL_VERIFY_SERVER_CERT", PDO_MYSQL_ATTR_SSL_VERIFY_SERVER_CERT);
#if PHP_VERSION_ID >= 80100
	ALIAS("ATTR_LOCAL_INFILE_DIRECTORY", PDO_MYSQL_ATTR_LOCAL_INFILE_DIRECTORY);
#endif

#if PHP_VERSION_ID >= 80400
	zend_class_entry *ce = register_class_Pdo_Mysql(php_pdo_get_dbh_ce());
	ce->create_object = pdo_dbh_new;
	if (php_pdo_register_driver(&driver) == FAILURE) {
		return FAILURE;
	}
	return php_pdo_register_driver_specific_ce(&driver, ce);
#else
	return php_pdo_register_driver(&driver);
#endif
}

static PHP_MSHUTDOWN_FUNCTION(pdo_mysql)
{
	php_pdo_unregister_driver(&driver);
	return SUCCESS;
}

static PHP_MINFO_FUNCTION(pdo_mysql)
{
	php_info_print_table_start();
	php_info_print_table_row(2, "PDO Driver for MySQL", "enabled");
	php_info_print_table_row(2, "Client API version", CLIENT_VERSION);
	php_info_print_table_end();
}

static const zend_module_dep deps[] = { ZEND_MOD_REQUIRED("pdo") ZEND_MOD_END };

zend_module_entry phox_pdo_mysql_module = {
	STANDARD_MODULE_HEADER_EX, NULL,
	deps,
	"pdo_mysql",
	NULL,
	PHP_MINIT(pdo_mysql),
	PHP_MSHUTDOWN(pdo_mysql),
	NULL,
	NULL,
	PHP_MINFO(pdo_mysql),
	PHP_VERSION,
	STANDARD_MODULE_PROPERTIES,
};
