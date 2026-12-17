#include <errno.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int ensure_parent_directory(const char *database_path) {
    char path[4096];
    size_t length = strlen(database_path);
    if (length == 0 || length >= sizeof path) return 0;
    memcpy(path, database_path, length + 1);
    char *slash = strrchr(path, '/');
    if (!slash) return 1;
    if (slash == path) return 1;
    *slash = '\0';
    return mkdir(path, 0700) == 0 || errno == EEXIST;
}

static int create_schema(sqlite3 *db) {
    const char *sql =
        "PRAGMA journal_mode=WAL;"
        "CREATE TABLE IF NOT EXISTS sessions("
        "sid INTEGER PRIMARY KEY, venue TEXT, title TEXT, start TEXT,"
        "max_user INT, ttl INT, opened INT DEFAULT 1);"
        "CREATE TABLE IF NOT EXISTS inventory("
        "sid INT, seat TEXT, segment TEXT, pos INT, ord INT, price INT,"
        "owner INT DEFAULT 0, token TEXT, expiry INT DEFAULT 0,"
        "PRIMARY KEY(sid,seat), UNIQUE(sid,segment,pos));"
        "CREATE INDEX IF NOT EXISTS user_inventory ON inventory(owner,sid);";
    return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK;
}

static int seed_sample_show(sqlite3 *db) {
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) return 0;
    sqlite3_stmt *check = NULL;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM sessions LIMIT 1", -1, &check, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return 0;
    }
    int step = sqlite3_step(check);
    sqlite3_finalize(check);
    if (step == SQLITE_ROW) {
        int committed = sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK;
        if (!committed) sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return committed;
    }
    if (step != SQLITE_DONE) {
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        return 0;
    }
    sqlite3_stmt *show = NULL;
    sqlite3_stmt *seat = NULL;
    int ok = sqlite3_prepare_v2(db,
        "INSERT INTO sessions(sid,venue,title,start,max_user,ttl,opened) "
        "VALUES(1,'hall','ORBIT Interstellar','2027-01-17T18:30',2,90,1)",
        -1, &show, NULL) == SQLITE_OK;
    if (ok) ok = sqlite3_step(show) == SQLITE_DONE;
    sqlite3_finalize(show);

    if (ok) ok = sqlite3_prepare_v2(db,
        "INSERT INTO inventory(sid,seat,segment,pos,ord,price,owner,token,expiry) "
        "VALUES(1,?1,?2,?3,?4,?5,0,NULL,0)", -1, &seat, NULL) == SQLITE_OK;
    static const int prices[8] = {3800, 3800, 3200, 3200, 3200, 2400, 2400, 2400};
    for (int row = 0; ok && row < 8; row++) {
        for (int col = 1; ok && col <= 12; col++) {
            char id[8];
            char segment[8];
            int section = (col > 4) + (col > 8);
            snprintf(id, sizeof id, "%c%d", 'A' + row, col);
            snprintf(segment, sizeof segment, "%c%d", 'A' + row, section);
            sqlite3_reset(seat);
            sqlite3_clear_bindings(seat);
            ok = sqlite3_bind_text(seat, 1, id, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
                 sqlite3_bind_text(seat, 2, segment, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
                 sqlite3_bind_int(seat, 3, col) == SQLITE_OK &&
                 sqlite3_bind_int(seat, 4, row * 100 + col) == SQLITE_OK &&
                 sqlite3_bind_int(seat, 5, prices[row]) == SQLITE_OK &&
                 sqlite3_step(seat) == SQLITE_DONE;
        }
    }
    sqlite3_finalize(seat);
    if (ok) ok = sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK;
    if (!ok) sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    return ok;
}

int main(int argc, char **argv) {
    char database_path[4096];
    if (argc > 2) {
        fprintf(stderr, "Usage: seed-db [DATABASE_PATH]\n");
        return 2;
    }
    if (argc == 2) {
        if (snprintf(database_path, sizeof database_path, "%s", argv[1]) >= (int)sizeof database_path)
            return 2;
    } else {
        const char *directory = getenv("SPACEFLOW_DATA");
        if (!directory || !*directory) directory = "data";
        if (snprintf(database_path, sizeof database_path, "%s/bookings.sqlite3", directory) >=
            (int)sizeof database_path) return 2;
    }
    if (!ensure_parent_directory(database_path)) {
        perror("create database directory");
        return 1;
    }

    sqlite3 *db = NULL;
    if (sqlite3_open(database_path, &db) != SQLITE_OK) {
        fprintf(stderr, "Cannot open database %s: %s\n", database_path,
                db ? sqlite3_errmsg(db) : "out of memory");
        sqlite3_close(db);
        return 1;
    }
    int ok = create_schema(db) && seed_sample_show(db);
    if (!ok) fprintf(stderr, "Database initialization failed: %s\n", sqlite3_errmsg(db));
    else printf("Database ready: %s\n", database_path);
    sqlite3_close(db);
    return ok ? 0 : 1;
}
