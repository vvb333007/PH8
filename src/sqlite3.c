/*
 * PH7-ESP32 - embeddable PHP bytecode compiler & virtual machine,
 * ported and maintained for ESP32/FreeRTOS, Linux and Windows(Cygwin).
 *
 * Copyright (C) 2026 Viacheslav Logunov <vvb333007@gmail.com>
 *
 * Licensed under the Symisc Public License (modified BSD with mandatory
 * source disclosure, clause 3); Full terms: see LICENSE. Contacts: see CONTACTS.
 */

#if PH7_ENABLE_SQLITE3
/*
 * SQLite3 wrapper for PH8
 *
 * A database and a statement are passed to the script as resources (ph7_resource). The SQLite3 /
 * SQLite3Stmt / SQLite3Result classes are built on top of these functions:
 * every method of the class maps to exactly one function here. Classes are implemented as extensions
 * in 'Libraries/ext/sqlite3' 
 *
 *   1 Both handles are reference counted resources, the resource magic tells who is who;
 *     PhSqliteDb/PhSqliteStmt live in the resource's aBlob; All allocated on VM arean
 *
 *   2 SQLite has its own global allocator (sqlite3_config()), so every connection must be
 *     closed before the VM goes away. The resource destructors do it
 *
 *   3 sqlite3_close() / sqlite3_finalize() from the script close the handle at once
 *     (via ph7_resource_close()). The resource stays allocated while the script still holds it,
 *     but it is refused by every function (is in CLOSED state)
 *
 *   4 Statement holds a reference to its connection resource, so the connection memory
 *     lives longer than statements. The connection is closed with sqlite3_close_v2(): if the script
 *     closes it while statements are still alive, SQLite keeps it as a zombie
 *
 *   5 Result rows are read with one row look-ahead: execute() makes the first
 *     sqlite3_step(), every fetch_array() returns the pending row and steps once
 *     more. This way execute() also works for INSERT/UPDATE statements.
 */

#include "ph7int.h"  /* pCtx->pVm */
#include "sqlite3/sqlite3.h" /* SQLite3 library header */

/* Resource types (ph7_resource magic) */
enum {
  PH8_SQLITE_DB_MAGIC   = 0x53514C44u, /* 'SQLD' */
  PH8_SQLITE_STMT_MAGIC = 0x53514C53u, /* 'SQLS' */
};

/* Fetch modes, same values as SQLITE3_ASSOC, SQLITE3_NUM and SQLITE3_BOTH in PHP 
*/
enum {
  PH8_SQLITE_ASSOC = 1,
  PH8_SQLITE_NUM   = 2,
  PH8_SQLITE_BOTH  = 3,
};

typedef struct PhSqliteDb PhSqliteDb;
typedef struct PhSqliteStmt PhSqliteStmt;

/* SQLite3 DB resource user data (PH8_SQLITE_DB_MAGIC)
*/
struct PhSqliteDb {
  sqlite3 *pDb;             /* NULL until opened */
};

/* SQLite3 statement resource user data (PH8_SQLITE_STMT_MAGIC)
*/
struct PhSqliteStmt {
  sqlite3_stmt *pStmt;      /* NULL until prepared */
  ph7_resource *pOwnerRes;  /* Connection resource, one reference held */
  int iStepRc;              /* result of the last sqlite3_step(): SQLITE_ROW means an unread row is pending */
};

/* Per-VM state.
 * Nothing to keep from now on; kept for ph7_sqlite_init(), ph7_sqlite_reset() and pVm->pSQLite 
 * TODO: refactor; we do not need reset anymore: destructors do that
 */
struct ph7_sqlite {
  ph7_vm *pVm;
};


/* Handle management                                                        */


/* Destructor of a connection resource: sqlite3_close() or the last reference dropped */
static void PhSqliteDbDestroy(ph7_vm *pVm, ph7_resource *pRes) {
  PhSqliteDb *pDb = (PhSqliteDb *)ph7_resource_blob(pRes);

  SXUNUSED(pVm);
  if (pDb->pDb != NULL) {
    /* _v2: if statements are still alive the connection becomes a zombie and is
     * closed by SQLite when the last of them is finished
     */
    sqlite3_close_v2(pDb->pDb);
    pDb->pDb = NULL;
  }
}

/* 
 * Destructor of a statement resource: sqlite3_finalize() or the last reference gone
 */
static void PhSqliteStmtDestroy(ph7_vm *pVm, ph7_resource *pRes) {
  PhSqliteStmt *pStmt = (PhSqliteStmt *)ph7_resource_blob(pRes);

  if (pStmt->pStmt != NULL) {
    sqlite3_finalize(pStmt->pStmt);
    pStmt->pStmt = NULL;
  }
  if (pStmt->pOwnerRes != NULL) {
    ph7_resource_release(pVm, pStmt->pOwnerRes);
    pStmt->pOwnerRes = NULL;
  }
}

/* Connection of a live statement
*/
static sqlite3 *PhSqliteStmtDb(PhSqliteStmt *pStmt) {
  PhSqliteDb *pDb = (PhSqliteDb *)ph7_resource_blob(pStmt->pOwnerRes);
  return pDb->pDb;
}

/*
 * ph7_sqlite_reset() used to close every handle the script forgot to close. The resource
 * destructors do it now, so there is nothing left to do. Kept for the callers, TODO: remove all references to this function
 */
void ph7_sqlite_reset(ph7_sqlite *pState) {
  SXUNUSED(pState);
}

/* Get an open connection from the argument.
 * Throws a warning and returns NULL if it is not one.
*/
static PhSqliteDb *PhSqliteGetDb(ph7_context *pCtx, ph7_value *pArg) {
  ph7_resource *pRes;
  PhSqliteDb *pDb;

  pRes = ph7_value_to_resource(pArg);
  if (pRes == NULL) {
    ph7_context_throw_error(pCtx, PH7_CTX_WARNING, "Expecting a database resource");
    return NULL;
  }
  if (ph7_resource_is_closed(pRes)) {
    ph7_context_throw_error(pCtx, PH7_CTX_WARNING, "Database is already closed");
    return NULL;
  }
  pDb = (PhSqliteDb *)ph7_resource_data(pRes, PH8_SQLITE_DB_MAGIC);
  if (pDb == NULL) {
    ph7_context_throw_error(pCtx, PH7_CTX_WARNING, "Not a database resource");
    return NULL;
  }
  return pDb;
}

/* Get a live statement (of an open connection) from an argument
*/
static PhSqliteStmt *PhSqliteGetStmt(ph7_context *pCtx, ph7_value *pArg) {
  ph7_resource *pRes;
  PhSqliteStmt *pStmt;

  pRes = ph7_value_to_resource(pArg);
  if (pRes == NULL) {
    ph7_context_throw_error(pCtx, PH7_CTX_WARNING, "Expecting a statement resource");
    return NULL;
  }
  if (ph7_resource_is_closed(pRes)) {
    ph7_context_throw_error(pCtx, PH7_CTX_WARNING, "Statement is already finalized");
    return NULL;
  }
  pStmt = (PhSqliteStmt *)ph7_resource_data(pRes, PH8_SQLITE_STMT_MAGIC);
  if (pStmt == NULL) {
    ph7_context_throw_error(pCtx, PH7_CTX_WARNING, "Not a statement resource");
    return NULL;
  }
  if (ph7_resource_is_closed(pStmt->pOwnerRes)) {
    ph7_context_throw_error(pCtx, PH7_CTX_WARNING, "Database of this statement is already closed");
    return NULL;
  }
  return pStmt;
}

/* Return false when the script passed too few arguments
*/
static int PhSqliteCheckArgs(ph7_context *pCtx, int nArg, int nMinimum, const char *zFunc) {
  if (nArg < nMinimum) {
    ph7_context_throw_error_format(pCtx, PH7_CTX_WARNING, "%s() expects at least %d argument(s)", zFunc, nMinimum);
    return 0;
  }
  return 1;
}


/* Value conversion                                                         */


/* Store column iCol of the current row into a PH8 value, preserving the SQLite type
*/
static void PhSqliteColumnToValue(ph7_value *pValue, sqlite3_stmt *pStmt, int iCol) {
  const char *zData;
  int nBytes;

  switch (sqlite3_column_type(pStmt, iCol)) {
    case SQLITE_INTEGER:
      ph7_value_int64(pValue, sqlite3_column_int64(pStmt, iCol));
      break;
    case SQLITE_FLOAT:
      ph7_value_double(pValue, sqlite3_column_double(pStmt, iCol));
      break;
    case SQLITE_NULL:
      ph7_value_null(pValue);
      break;
    case SQLITE_BLOB:
      zData = (const char *)sqlite3_column_blob(pStmt, iCol);
      nBytes = sqlite3_column_bytes(pStmt, iCol);
      ph7_value_string(pValue, zData != NULL ? zData : "", nBytes);
      break;
    default: /* SQLITE_TEXT */
      zData = (const char *)sqlite3_column_text(pStmt, iCol);
      nBytes = sqlite3_column_bytes(pStmt, iCol);
      ph7_value_string(pValue, zData != NULL ? zData : "", nBytes);
      break;
  }
}

/*
 * Bind a PH8 value to a statement parameter.
 * iType is one of SQLITE_INTEGER, SQLITE_FLOAT, SQLITE_TEXT, SQLITE_BLOB, SQLITE_NULL
 * or 0, which means "choose by the type of the value".
 * SQLITE_TRANSIENT makes SQLite copy the data, the value can change before sqlite3_step().
 */
static int PhSqliteBindValue(sqlite3_stmt *pStmt, int iParam, ph7_value *pValue, int iType) {
  const char *zData;
  int nBytes;

  if (iType == 0) {
    if (ph7_value_is_null(pValue)) {
      iType = SQLITE_NULL;
    } else if (ph7_value_is_int(pValue) || ph7_value_is_bool(pValue)) {
      iType = SQLITE_INTEGER;
    } else if (ph7_value_is_float(pValue)) {
      iType = SQLITE_FLOAT;
    } else {
      iType = SQLITE_TEXT;
    }
  }

  switch (iType) {
    case SQLITE_INTEGER:
      return sqlite3_bind_int64(pStmt, iParam, ph7_value_to_int64(pValue));
    case SQLITE_FLOAT:
      return sqlite3_bind_double(pStmt, iParam, ph7_value_to_double(pValue));
    case SQLITE_NULL:
      return sqlite3_bind_null(pStmt, iParam);
    case SQLITE_BLOB:
      zData = ph7_value_to_string(pValue, &nBytes);
      return sqlite3_bind_blob(pStmt, iParam, zData, nBytes, SQLITE_TRANSIENT);
    default: /* SQLITE_TEXT */
      zData = ph7_value_to_string(pValue, &nBytes);
      return sqlite3_bind_text(pStmt, iParam, zData, nBytes, SQLITE_TRANSIENT);
  }
}


/* Script-visible functions                                                 */


/* resource|false sqlite3_open(string $zPath) */
static int PH8_sqlite3_open(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  ph7_resource *pRes;
  PhSqliteDb *pDb;
  const char *zPath;
  int nPathLen;
  int iRc;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_open")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  zPath = ph7_value_to_string(apArg[0], &nPathLen);

  pRes = ph7_resource_new(pCtx->pVm, sizeof(PhSqliteDb), PH8_SQLITE_DB_MAGIC, PhSqliteDbDestroy);
  if (pRes == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pDb = (PhSqliteDb *)ph7_resource_blob(pRes);

  iRc = sqlite3_open(zPath, &pDb->pDb);
  if (iRc != SQLITE_OK) {
    ph7_context_throw_error_format(pCtx, PH7_CTX_WARNING, "Cannot open database: %s",
                                   pDb->pDb != NULL ? sqlite3_errmsg(pDb->pDb) : "out of memory");
    
    ph7_resource_release(pCtx->pVm, pRes);
    ph7_result_bool(pCtx, 0);

    return PH7_OK;
  }


  ph7_result_resource(pCtx, pRes);
  return PH7_OK;
}

/* bool sqlite3_close(resource $oDb)
*/
static int PH8_sqlite3_close(ph7_context *pCtx, int nArg, ph7_value **apArg) {

  PhSqliteDb *pDb;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_close")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pDb = PhSqliteGetDb(pCtx, apArg[0]);
  if (pDb == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  /* Close it now (PhSqliteDbDestroy()). The resource lives while the script holds it */
  ph7_resource_close(pCtx->pVm, ph7_value_to_resource(apArg[0]));
  ph7_result_bool(pCtx, 1);
  return PH7_OK;
}

/* bool sqlite3_exec(resource $oDb, string $zSql)
*/
static int PH8_sqlite3_exec(ph7_context *pCtx, int nArg, ph7_value **apArg) {

  PhSqliteDb *pDb;
  const char *zSql;
  char *zErrMsg = NULL;
  int nSqlLen;
  int iRc;

  if (!PhSqliteCheckArgs(pCtx, nArg, 2, "sqlite3_exec")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pDb = PhSqliteGetDb(pCtx, apArg[0]);
  if (pDb == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  zSql = ph7_value_to_string(apArg[1], &nSqlLen);

  iRc = sqlite3_exec(pDb->pDb, zSql, NULL, NULL, &zErrMsg);
  if (iRc != SQLITE_OK) {
    ph7_context_throw_error_format(pCtx, PH7_CTX_WARNING, "sqlite3_exec(): %s", zErrMsg != NULL ? zErrMsg : "unknown error");
    sqlite3_free(zErrMsg);
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  ph7_result_bool(pCtx, 1);
  return PH7_OK;
}

/* mixed sqlite3_query_single(resource $oDb, string $zSql): first column of the first row, null if no rows, false on error
*/
static int PH8_sqlite3_query_single(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteDb *pDb;
  sqlite3_stmt *pStmt = NULL;
  ph7_value *pValue;
  const char *zSql;
  int nSqlLen;
  int iRc;

  if (!PhSqliteCheckArgs(pCtx, nArg, 2, "sqlite3_query_single")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pDb = PhSqliteGetDb(pCtx, apArg[0]);
  if (pDb == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  zSql = ph7_value_to_string(apArg[1], &nSqlLen);

  iRc = sqlite3_prepare_v2(pDb->pDb, zSql, nSqlLen, &pStmt, NULL);
  if (iRc != SQLITE_OK) {
    ph7_context_throw_error_format(pCtx, PH7_CTX_WARNING, "sqlite3_query_single(): %s", sqlite3_errmsg(pDb->pDb));
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }

  iRc = sqlite3_step(pStmt);
  if (iRc == SQLITE_ROW) {
    pValue = ph7_context_new_scalar(pCtx);
    if (pValue != NULL) {
      PhSqliteColumnToValue(pValue, pStmt, 0);
      ph7_result_value(pCtx, pValue);
    } else {
      ph7_result_bool(pCtx, 0);
    }
  } else if (iRc == SQLITE_DONE) {
    ph7_result_null(pCtx);
  } else {
    ph7_context_throw_error_format(pCtx, PH7_CTX_WARNING, "sqlite3_query_single(): %s", sqlite3_errmsg(pDb->pDb));
    ph7_result_bool(pCtx, 0);
  }

  sqlite3_finalize(pStmt);
  return PH7_OK;
}

/* resource|false sqlite3_prepare(resource $oDb, string $zSql) */
static int PH8_sqlite3_prepare(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  ph7_resource *pRes;
  PhSqliteDb *pDb;
  PhSqliteStmt *pStmt;
  const char *zSql;
  int nSqlLen;
  int iRc;

  if (!PhSqliteCheckArgs(pCtx, nArg, 2, "sqlite3_prepare")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pDb = PhSqliteGetDb(pCtx, apArg[0]);
  if (pDb == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  zSql = ph7_value_to_string(apArg[1], &nSqlLen);

  pRes = ph7_resource_new(pCtx->pVm, sizeof(PhSqliteStmt), PH8_SQLITE_STMT_MAGIC, PhSqliteStmtDestroy);
  if (pRes == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pStmt = (PhSqliteStmt *)ph7_resource_blob(pRes);
  /* The statement keeps its connection alive */
  pStmt->pOwnerRes = ph7_value_to_resource(apArg[0]);
  ph7_resource_ref(pStmt->pOwnerRes);
  pStmt->iStepRc = SQLITE_DONE;

  iRc = sqlite3_prepare_v2(pDb->pDb, zSql, nSqlLen, &pStmt->pStmt, NULL);
  if (iRc != SQLITE_OK) {
    ph7_context_throw_error_format(pCtx, PH7_CTX_WARNING, "sqlite3_prepare(): %s", sqlite3_errmsg(pDb->pDb));
    /* The destructor drops the reference to the connection */
    ph7_resource_release(pCtx->pVm, pRes);
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }

  /* The result takes our reference */
  ph7_result_resource(pCtx, pRes);
  return PH7_OK;
}

/* NOTE: the statement must be reset before binding;
 * SQLite3Stmt::bindValue() does it, direct callers must call sqlite3_reset() first
 * bool sqlite3_bind_value(resource $oStmt, int|string $mParam, mixed $mValue [, int $iType])
 */
static int PH8_sqlite3_bind_value(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteStmt *pStmt;
  int iParam;
  int iType = 0;
  int iRc;

  if (!PhSqliteCheckArgs(pCtx, nArg, 3, "sqlite3_bind_value")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pStmt = PhSqliteGetStmt(pCtx, apArg[0]);
  if (pStmt == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }

  if (ph7_value_is_string(apArg[1])) {
    /* Named parameter, the name must include the prefix, i.e. ':name' */
    iParam = sqlite3_bind_parameter_index(pStmt->pStmt, ph7_value_to_string(apArg[1], NULL));
  } else {
    iParam = ph7_value_to_int(apArg[1]);
  }
  if (iParam <= 0 || iParam > sqlite3_bind_parameter_count(pStmt->pStmt)) {
    ph7_context_throw_error(pCtx, PH7_CTX_WARNING, "sqlite3_bind_value(): no such parameter");
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }

  if (nArg > 3) {
    iType = ph7_value_to_int(apArg[3]);
  }

  iRc = PhSqliteBindValue(pStmt->pStmt, iParam, apArg[2], iType);
  ph7_result_bool(pCtx, iRc == SQLITE_OK);
  return PH7_OK;
}

/* bool sqlite3_execute(resource $oStmt): restart the statement and make the first step
*/
static int PH8_sqlite3_execute(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteStmt *pStmt;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_execute")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pStmt = PhSqliteGetStmt(pCtx, apArg[0]);
  if (pStmt == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }

  sqlite3_reset(pStmt->pStmt);
  pStmt->iStepRc = sqlite3_step(pStmt->pStmt);

  if (pStmt->iStepRc != SQLITE_ROW && pStmt->iStepRc != SQLITE_DONE) {
    ph7_context_throw_error_format(pCtx, PH7_CTX_WARNING, "sqlite3_execute(): %s", sqlite3_errmsg(PhSqliteStmtDb(pStmt)));
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  ph7_result_bool(pCtx, 1);
  return PH7_OK;
}

/* bool sqlite3_reset(resource $oStmt)
*/
static int PH8_sqlite3_reset(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteStmt *pStmt;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_reset")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pStmt = PhSqliteGetStmt(pCtx, apArg[0]);
  if (pStmt == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  sqlite3_reset(pStmt->pStmt);
  pStmt->iStepRc = SQLITE_DONE;
  ph7_result_bool(pCtx, 1);
  return PH7_OK;
}

/* array|false sqlite3_fetch_array(resource $oStmt [, int $iMode = 3])
*/
static int PH8_sqlite3_fetch_array(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteStmt *pStmt;
  ph7_value *pArray;
  ph7_value *pValue;
  int iMode = PH8_SQLITE_BOTH;
  int nColumns;
  int iCol;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_fetch_array")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pStmt = PhSqliteGetStmt(pCtx, apArg[0]);
  if (pStmt == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  if (nArg > 1) {
    iMode = ph7_value_to_int(apArg[1]);
  }

  /* No pending row: the result set is exhausted */
  if (pStmt->iStepRc != SQLITE_ROW) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }

  /* Both values are released automatically when the call returns */
  pArray = ph7_context_new_array(pCtx);
  pValue = ph7_context_new_scalar(pCtx);
  if (pArray == NULL || pValue == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }

  nColumns = sqlite3_column_count(pStmt->pStmt);
  for (iCol = 0; iCol < nColumns; iCol++) {
    PhSqliteColumnToValue(pValue, pStmt->pStmt, iCol);
    if (iMode & PH8_SQLITE_NUM) {
      ph7_array_add_intkey_elem(pArray, iCol, pValue);
    }
    if (iMode & PH8_SQLITE_ASSOC) {
      ph7_array_add_strkey_elem(pArray, sqlite3_column_name(pStmt->pStmt, iCol), pValue);
    }
    ph7_value_reset_string_cursor(pValue);
  }
  ph7_result_value(pCtx, pArray);

  /* The row is copied, now it is safe to move on to the next one */
  pStmt->iStepRc = sqlite3_step(pStmt->pStmt);
  return PH7_OK;
}

/* bool sqlite3_finalize(resource $oStmt)
*/
static int PH8_sqlite3_finalize(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteStmt *pStmt;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_finalize")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pStmt = PhSqliteGetStmt(pCtx, apArg[0]);
  if (pStmt == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  /* Finalize it now (PhSqliteStmtDestroy()). The resource lives while the script holds it */
  ph7_resource_close(pCtx->pVm, ph7_value_to_resource(apArg[0]));
  ph7_result_bool(pCtx, 1);
  return PH7_OK;
}

/* int sqlite3_last_insert_rowid(resource $oDb) */
static int PH8_sqlite3_last_insert_rowid(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteDb *pDb;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_last_insert_rowid")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pDb = PhSqliteGetDb(pCtx, apArg[0]);
  if (pDb == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  ph7_result_int64(pCtx, sqlite3_last_insert_rowid(pDb->pDb));
  return PH7_OK;
}

/* int sqlite3_changes(resource $oDb) */
static int PH8_sqlite3_changes(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteDb *pDb;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_changes")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pDb = PhSqliteGetDb(pCtx, apArg[0]);
  if (pDb == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  ph7_result_int(pCtx, sqlite3_changes(pDb->pDb));
  return PH7_OK;
}

/* string sqlite3_last_error_msg(resource $oDb) */
static int PH8_sqlite3_last_error_msg(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteDb *pDb;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_last_error_msg")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pDb = PhSqliteGetDb(pCtx, apArg[0]);
  if (pDb == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  ph7_result_string(pCtx, sqlite3_errmsg(pDb->pDb), -1);
  return PH7_OK;
}

/* int sqlite3_last_error_code(resource $oDb) */
static int PH8_sqlite3_last_error_code(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteDb *pDb;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_last_error_code")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pDb = PhSqliteGetDb(pCtx, apArg[0]);
  if (pDb == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  ph7_result_int(pCtx, sqlite3_errcode(pDb->pDb));
  return PH7_OK;
}


/* int sqlite3_num_columns(resource $oStmt) */
static int PH8_sqlite3_num_columns(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteStmt *pStmt;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_num_columns")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pStmt = PhSqliteGetStmt(pCtx, apArg[0]);
  if (pStmt == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  ph7_result_int(pCtx, sqlite3_column_count(pStmt->pStmt));
  return PH7_OK;
}

/* string|false sqlite3_column_name(resource $oStmt, int $iColumn) */
static int PH8_sqlite3_column_name(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteStmt *pStmt;
  const char *zName;
  int iColumn;

  if (!PhSqliteCheckArgs(pCtx, nArg, 2, "sqlite3_column_name")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pStmt = PhSqliteGetStmt(pCtx, apArg[0]);
  if (pStmt == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }

  iColumn = ph7_value_to_int(apArg[1]);
  if (iColumn < 0 || iColumn >= sqlite3_column_count(pStmt->pStmt)) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }

  zName = sqlite3_column_name(pStmt->pStmt, iColumn);
  if (zName == NULL) {
    /* SQLite returns NULL only when it runs out of memory */
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  ph7_result_string(pCtx, zName, -1);
  return PH7_OK;
}

/*
 * int|false sqlite3_column_type(resource $oStmt, int $iColumn)
 *
 * Because of the one row look-ahead (see the header of this file), the "current"
 * row here is the pending one: the row the next sqlite3_fetch_array() will return.
 * When no row is pending, the result is false.
 */
static int PH8_sqlite3_column_type(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteStmt *pStmt;
  int iColumn;

  if (!PhSqliteCheckArgs(pCtx, nArg, 2, "sqlite3_column_type")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pStmt = PhSqliteGetStmt(pCtx, apArg[0]);
  if (pStmt == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }

  /* sqlite3_column_type() is valid only while sqlite3_step() has returned SQLITE_ROW */
  if (pStmt->iStepRc != SQLITE_ROW) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }

  iColumn = ph7_value_to_int(apArg[1]);
  if (iColumn < 0 || iColumn >= sqlite3_column_count(pStmt->pStmt)) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  ph7_result_int(pCtx, sqlite3_column_type(pStmt->pStmt, iColumn));
  return PH7_OK;
}

/* int sqlite3_bind_parameter_count(resource $oStmt) */
static int PH8_sqlite3_bind_parameter_count(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteStmt *pStmt;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_bind_parameter_count")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pStmt = PhSqliteGetStmt(pCtx, apArg[0]);
  if (pStmt == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  ph7_result_int(pCtx, sqlite3_bind_parameter_count(pStmt->pStmt));
  return PH7_OK;
}

/* bool sqlite3_clear_bindings(resource $oStmt) */
static int PH8_sqlite3_clear_bindings(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteStmt *pStmt;
  int iRc;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_clear_bindings")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pStmt = PhSqliteGetStmt(pCtx, apArg[0]);
  if (pStmt == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  iRc = sqlite3_clear_bindings(pStmt->pStmt);
  ph7_result_bool(pCtx, iRc == SQLITE_OK);
  return PH7_OK;
}

/* string|false sqlite3_sql(resource $oStmt) */
static int PH8_sqlite3_sql(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteStmt *pStmt;
  const char *zSql;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_sql")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pStmt = PhSqliteGetStmt(pCtx, apArg[0]);
  if (pStmt == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }

  zSql = sqlite3_sql(pStmt->pStmt);
  if (zSql == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  ph7_result_string(pCtx, zSql, -1);
  return PH7_OK;
}

/* bool sqlite3_stmt_readonly(resource $oStmt) */
static int PH8_sqlite3_stmt_readonly(ph7_context *pCtx, int nArg, ph7_value **apArg) {
  PhSqliteStmt *pStmt;

  if (!PhSqliteCheckArgs(pCtx, nArg, 1, "sqlite3_stmt_readonly")) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  pStmt = PhSqliteGetStmt(pCtx, apArg[0]);
  if (pStmt == NULL) {
    ph7_result_bool(pCtx, 0);
    return PH7_OK;
  }
  ph7_result_bool(pCtx, sqlite3_stmt_readonly(pStmt->pStmt) != 0);
  return PH7_OK;
}


/* Registration                                                             */




static const struct {

  const char *zName;
  int (*xFunc)(ph7_context *, int, ph7_value **);

} aSqliteFuncs[] = {

  { "sqlite3_open",             PH8_sqlite3_open },
  { "sqlite3_close",            PH8_sqlite3_close },
  { "sqlite3_exec",             PH8_sqlite3_exec },
  { "sqlite3_query_single",     PH8_sqlite3_query_single },
  { "sqlite3_prepare",          PH8_sqlite3_prepare },
  { "sqlite3_bind_value",       PH8_sqlite3_bind_value },
  { "sqlite3_execute",          PH8_sqlite3_execute },
  { "sqlite3_reset",            PH8_sqlite3_reset },
  { "sqlite3_fetch_array",      PH8_sqlite3_fetch_array },
  { "sqlite3_finalize",         PH8_sqlite3_finalize },
  { "sqlite3_last_insert_rowid", PH8_sqlite3_last_insert_rowid },
  { "sqlite3_changes",          PH8_sqlite3_changes },
  { "sqlite3_last_error_msg",   PH8_sqlite3_last_error_msg },
  { "sqlite3_last_error_code",  PH8_sqlite3_last_error_code },
  { "sqlite3_num_columns",         PH8_sqlite3_num_columns },
  { "sqlite3_column_name",         PH8_sqlite3_column_name },
  { "sqlite3_column_type",         PH8_sqlite3_column_type },
  { "sqlite3_bind_parameter_count", PH8_sqlite3_bind_parameter_count },
  { "sqlite3_clear_bindings",      PH8_sqlite3_clear_bindings },
  { "sqlite3_sql",                 PH8_sqlite3_sql },
  { "sqlite3_stmt_readonly",       PH8_sqlite3_stmt_readonly },

};


/* The type constants have the same values in PHP and in SQLite, so they can be taken from sqlite3.h */
static const struct {

  const char *zName;
  int         nValue;

} aSqliteConsts[] = {

  { "SQLITE3_ASSOC",   PH8_SQLITE_ASSOC },
  { "SQLITE3_NUM",     PH8_SQLITE_NUM },
  { "SQLITE3_BOTH",    PH8_SQLITE_BOTH },
  { "SQLITE3_INTEGER", SQLITE_INTEGER },
  { "SQLITE3_FLOAT",   SQLITE_FLOAT },
  { "SQLITE3_TEXT",    SQLITE_TEXT },
  { "SQLITE3_BLOB",    SQLITE_BLOB },
  { "SQLITE3_NULL",    SQLITE_NULL },

};

/* Constant callback: the value travels in the user data pointer */
static void PH8_sqlite_const(ph7_value *pValue, void *pUserData) {
  ph7_value_int(pValue, (int)(size_t)pUserData);
}

/*
 * Register the wrapper in a VM. Call it right after the VM is created.
 * On success *ppState receives the per-VM state (ph7_sqlite_reset() on it is a no-op now:
 * the handles are closed by the resource destructors).
 */
int ph7_sqlite_init(ph7_vm *pVm, ph7_sqlite **ppState) {
  ph7_sqlite *pState;
  int nIndex;
  int iRc;

  /* TODO: configure sqlite3 to use our own memory allocator, which uses VM's arena */

  /* Do not reinitialize if was initialized already */
  if (pVm->pSQLite != NULL) {
    *ppState = pVm->pSQLite;
    return PH7_OK;
  }

  pState = (ph7_sqlite *)SyMemBackendPoolAlloc(&pVm->sAllocator, sizeof(ph7_sqlite));
  if (pState == NULL) {
    return PH7_NOMEM;
  }
  pState->pVm = pVm;

  for (nIndex = 0; nIndex < (int)(sizeof(aSqliteFuncs) / sizeof(aSqliteFuncs[0])); nIndex++) {
    iRc = ph7_create_function(pVm, aSqliteFuncs[nIndex].zName, aSqliteFuncs[nIndex].xFunc, pState);
    if (iRc != PH7_OK) {
      SyMemBackendPoolFree(&pVm->sAllocator, pState);
      return iRc;
    }
  }

  /* Unlike other extensions, SQLite3 has its constants as builtins;
   * This is an experiment: to see if it is better that runtime constants
   */
  for (nIndex = 0; nIndex < (int)(sizeof(aSqliteConsts) / sizeof(aSqliteConsts[0])); nIndex++) {
    iRc = ph7_create_constant(pVm, aSqliteConsts[nIndex].zName, PH8_sqlite_const, (void *)(size_t)aSqliteConsts[nIndex].nValue);
    if (iRc != PH7_OK) {
      SyMemBackendPoolFree(&pVm->sAllocator, pState);
      return iRc;
    }
  }

  /* Store SQLite3 state in the VM */
  pVm->pSQLite = *ppState = pState;

  return PH7_OK;
}
#endif //#if PH7_ENABLE_SQLITE3
