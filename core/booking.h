#pragma once
#include <sqlite3.h>

/* Binary protocol requests are decoded into this SQLite booking command. */
typedef struct {
    char action[12];      /* HOLD、FIND、CONFIRM、CANCEL */
    char key[40];         /* 起始座號、預約憑證或 FIND 的 "-" */
    int session;          /* 場次編號 */
    int user;             /* 使用者編號 */
    int count;            /* 單人 1 張，連座 2 張 */
    int budget;           /* 每張票的預算上限 */
} Request;

typedef enum { OK, BUSY_SEAT, LIMIT, STALE, NONE, CLOSED, ERROR_DB } Result;

typedef struct {
    Result code;
    char value[40];       /* 推薦座號或保留成功後的憑證 */
} Reply;

Reply suggest(sqlite3 *db, const Request *q);
Reply reserve(sqlite3 *db, const Request *q);
Reply confirm(sqlite3 *db, const Request *q);
Reply cancel(sqlite3 *db, const Request *q);
