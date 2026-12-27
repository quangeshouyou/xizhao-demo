#include "sqlite_dyn.h"
#ifdef USE_AMALGAMATION
#include "sqlite3.h"
SqlApi S = {
    sqlite3_open_v2, sqlite3_close, sqlite3_exec, sqlite3_prepare_v2, sqlite3_step, sqlite3_finalize,
    sqlite3_bind_text, sqlite3_bind_int64, sqlite3_column_text, sqlite3_column_int, sqlite3_column_int64,
    sqlite3_column_count, sqlite3_column_name, sqlite3_errmsg, sqlite3_free, sqlite3_changes, sqlite3_last_insert_rowid,
    sqlite3_backup_init, sqlite3_backup_step, sqlite3_backup_finish
};
int SqlInit(void) { return 1; }
#else

SqlApi S = {0};

int SqlInit(void) {
    HMODULE h = LoadLibraryA("winsqlite3.dll");
    if (!h) h = LoadLibraryA("sqlite3.dll");
    if (!h) return 0;
    S.open_v2 = (void*)GetProcAddress(h, "sqlite3_open_v2");
    S.close = (void*)GetProcAddress(h, "sqlite3_close");
    S.exec = (void*)GetProcAddress(h, "sqlite3_exec");
    S.prepare_v2 = (void*)GetProcAddress(h, "sqlite3_prepare_v2");
    S.step = (void*)GetProcAddress(h, "sqlite3_step");
    S.finalize = (void*)GetProcAddress(h, "sqlite3_finalize");
    S.bind_text = (void*)GetProcAddress(h, "sqlite3_bind_text");
    S.bind_int64 = (void*)GetProcAddress(h, "sqlite3_bind_int64");
    S.column_text = (void*)GetProcAddress(h, "sqlite3_column_text");
    S.column_int = (void*)GetProcAddress(h, "sqlite3_column_int");
    S.column_int64 = (void*)GetProcAddress(h, "sqlite3_column_int64");
    S.column_count = (void*)GetProcAddress(h, "sqlite3_column_count");
    S.column_name = (void*)GetProcAddress(h, "sqlite3_column_name");
    S.errmsg = (void*)GetProcAddress(h, "sqlite3_errmsg");
    S.free_fn = (void*)GetProcAddress(h, "sqlite3_free");
    S.changes = (void*)GetProcAddress(h, "sqlite3_changes");
    S.last_insert_rowid = (void*)GetProcAddress(h, "sqlite3_last_insert_rowid");
    S.backup_init = (void*)GetProcAddress(h, "sqlite3_backup_init");
    S.backup_step = (void*)GetProcAddress(h, "sqlite3_backup_step");
    S.backup_finish = (void*)GetProcAddress(h, "sqlite3_backup_finish");
    return S.open_v2 && S.exec && S.prepare_v2 && S.step && S.finalize;
}

#endif
