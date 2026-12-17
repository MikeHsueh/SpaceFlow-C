#include "booking.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

/* 前台的 HOLD 最多兩張，同組座位共用一個憑證。 */
static void make_token(char *token) {
    unsigned char bytes[16];
    sqlite3_randomness(sizeof(bytes), bytes);
    for (int i = 0; i < 16; i++) {
        snprintf(token + 2 * i, 3, "%02x", bytes[i]);
    }
}

/* 先找出可用的起始座號。segment 代表同一排、同一段走道內的座位。
   例如 D4 和 D5 雖然編號相鄰，卻在走道兩側，不能當成連座。 */
Reply suggest(sqlite3 *db, const Request *q) {
    const char *sql =
        "WITH available AS ("
        "  SELECT seat, segment, pos, ord FROM inventory "
        "  WHERE sid=?1 AND price<=?2 AND (owner=0 OR expiry BETWEEN 1 AND ?3)"
        "), mine AS ("
        "  SELECT count(*) AS used FROM inventory "
        "  WHERE sid=?1 AND owner=?4 AND (expiry=0 OR expiry>?3)"
        ") "
        "SELECT a.seat FROM available a "
        "LEFT JOIN available b ON b.segment=a.segment AND b.pos=a.pos+1 "
        "WHERE (?5=1 OR b.seat IS NOT NULL) "
        "AND (SELECT used FROM mine)+?5 <= (SELECT max_user FROM sessions WHERE sid=?1) "
        "ORDER BY a.ord LIMIT 1";

    sqlite3_stmt *stmt = NULL;
    Reply reply = {ERROR_DB, ""};
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return reply;
    if (sqlite3_bind_int(stmt, 1, q->session) != SQLITE_OK ||
        sqlite3_bind_int(stmt, 2, q->budget) != SQLITE_OK ||
        sqlite3_bind_int64(stmt, 3, time(NULL)) != SQLITE_OK ||
        sqlite3_bind_int(stmt, 4, q->user) != SQLITE_OK ||
        sqlite3_bind_int(stmt, 5, q->count) != SQLITE_OK) goto done;

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        reply.code = OK;
        snprintf(reply.value, sizeof(reply.value), "%s", sqlite3_column_text(stmt, 0));
    } else if (rc == SQLITE_DONE) {
        reply.code = NONE;
    }
done:
    sqlite3_finalize(stmt);
    return reply;
}

/* 1. 已確認的座位 expiry=0，保留中的座位 expiry>now，兩者都算入限額。 */
static Result check_limit(sqlite3 *db, const Request *q, time_t now) {
    const char *sql =
        "SELECT opened, max_user, "
        "  (SELECT count(*) FROM inventory "
        "   WHERE sid=?1 AND owner=?2 AND (expiry=0 OR expiry>?3)) "
        "FROM sessions WHERE sid=?1 AND venue='hall'";

    sqlite3_stmt *stmt = NULL;
    Result result = ERROR_DB;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return ERROR_DB;
    if (sqlite3_bind_int(stmt, 1, q->session) != SQLITE_OK ||
        sqlite3_bind_int(stmt, 2, q->user) != SQLITE_OK ||
        sqlite3_bind_int64(stmt, 3, now) != SQLITE_OK) goto done;

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        result = CLOSED;
    } else if (rc == SQLITE_ROW) {
        int opened = sqlite3_column_int(stmt, 0);
        int limit = sqlite3_column_int(stmt, 1);
        int used = sqlite3_column_int(stmt, 2);
        if (!opened) result = CLOSED;
        else if (used + q->count > limit) result = LIMIT;
        else result = OK;
    }
done:
    sqlite3_finalize(stmt);
    return result;
}

/* 2. 從選定的座位往右取一或兩席，只更新空位或已過期的保留。 */
static Result hold_seats(sqlite3 *db, const Request *q, time_t now, const char *token) {
    const char *sql =
        "WITH first_seat AS ("
        "  SELECT segment, pos FROM inventory WHERE sid=?1 AND seat=?2"
        ") "
        "UPDATE inventory SET owner=?3, token=?4, "
        "  expiry=?5+(SELECT ttl FROM sessions WHERE sid=?1) "
        "WHERE sid=?1 AND price<=?6 AND (owner=0 OR expiry BETWEEN 1 AND ?5) "
        "  AND segment=(SELECT segment FROM first_seat) "
        "  AND pos-(SELECT pos FROM first_seat) BETWEEN 0 AND ?7-1";

    sqlite3_stmt *stmt = NULL;
    Result result = ERROR_DB;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return ERROR_DB;
    if (sqlite3_bind_int(stmt, 1, q->session) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 2, q->key, -1, SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_int(stmt, 3, q->user) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 4, token, -1, SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_int64(stmt, 5, now) != SQLITE_OK ||
        sqlite3_bind_int(stmt, 6, q->budget) != SQLITE_OK ||
        sqlite3_bind_int(stmt, 7, q->count) != SQLITE_OK) goto done;

    if (sqlite3_step(stmt) == SQLITE_DONE) {
        result = sqlite3_changes(db) == q->count ? OK : BUSY_SEAT;
    }
done:
    sqlite3_finalize(stmt);
    return result;
}

/* 報告可從這裡開始。兩個人同時搶票時，SQLite 只允許一個寫入者。
   連座若只搶到一席，ROLLBACK 會把這一席也還回去。 */
Reply reserve(sqlite3 *db, const Request *q) {
    Reply reply = {ERROR_DB, ""};
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) return reply;

    time_t now = time(NULL);
    reply.code = check_limit(db, q, now);
    if (reply.code == OK) {
        make_token(reply.value);
        reply.code = hold_seats(db, q, now, reply.value);
    }
    if (reply.code == OK) {
        if (sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) return reply;
        reply.code = ERROR_DB;
    }
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    reply.value[0] = '\0';
    return reply;
}

/* 確認和取消都要核對場次、本人和預約憑證。一次更新整組座位。 */
static Reply update_order(sqlite3 *db, const Request *q, int confirming) {
    const char *sql;
    if (confirming) {
        /* 已確認的訂單可重送，逾期的保留無法確認。 */
        sql = "UPDATE inventory SET expiry=0 "
              "WHERE sid=?1 AND owner=?2 AND token=?3 AND (expiry=0 OR expiry>?4) "
              "AND EXISTS(SELECT 1 FROM sessions WHERE sid=?1 AND venue='hall')";
    } else {
        sql = "UPDATE inventory SET owner=0, token=NULL, expiry=0 "
              "WHERE sid=?1 AND owner=?2 AND token=?3 "
              "AND EXISTS(SELECT 1 FROM sessions WHERE sid=?1 AND venue='hall')";
    }

    sqlite3_stmt *stmt = NULL;
    Reply reply = {ERROR_DB, ""};
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return reply;
    if (sqlite3_bind_int(stmt, 1, q->session) != SQLITE_OK ||
        sqlite3_bind_int(stmt, 2, q->user) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 3, q->key, -1, SQLITE_TRANSIENT) != SQLITE_OK) goto done;
    if (confirming && sqlite3_bind_int64(stmt, 4, time(NULL)) != SQLITE_OK) goto done;
    if (sqlite3_step(stmt) == SQLITE_DONE) {
        reply.code = sqlite3_changes(db) > 0 ? OK : STALE;
    }
done:
    sqlite3_finalize(stmt);
    return reply;
}

Reply confirm(sqlite3 *db, const Request *q) {
    /* 先取得寫入權再讀時間，避免等待期間保留已逾時。 */
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)
        return (Reply){ERROR_DB, ""};
    Reply reply = update_order(db, q, 1);
    if (reply.code == OK) {
        if (sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) return reply;
        reply.code = ERROR_DB;
    }
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    return reply;
}

Reply cancel(sqlite3 *db, const Request *q) {
    return update_order(db, q, 0);
}
