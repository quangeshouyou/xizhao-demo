#pragma once
#include <windows.h>

#include "sqlite3.h"

typedef struct SqlApi {
    int (*open_v2)(const char*, sqlite3**, int, const char*);
    int (*close)(sqlite3*);
    int (*exec)(sqlite3*, const char*, int (*)(void*,int,char**,char**), void*, char**);
    int (*prepare_v2)(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
    int (*step)(sqlite3_stmt*);
    int (*finalize)(sqlite3_stmt*);
    int (*bind_text)(sqlite3_stmt*, int, const char*, int, sqlite3_destructor_type);
    int (*bind_int64)(sqlite3_stmt*, int, long long);
    const unsigned char* (*column_text)(sqlite3_stmt*, int);
    int (*column_int)(sqlite3_stmt*, int);
    long long (*column_int64)(sqlite3_stmt*, int);
    int (*column_count)(sqlite3_stmt*);
    const char* (*column_name)(sqlite3_stmt*, int);
    const char* (*errmsg)(sqlite3*);
    void (*free_fn)(void*);
    int (*changes)(sqlite3*);
    long long (*last_insert_rowid)(sqlite3*);
    sqlite3_backup* (*backup_init)(sqlite3*, const char*, sqlite3*, const char*);
    int (*backup_step)(sqlite3_backup*, int);
    int (*backup_finish)(sqlite3_backup*);
} SqlApi;

extern SqlApi S;
int SqlInit(void);
