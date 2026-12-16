/* ============================================================
 * sqlitefs.c — FUSE 3 файловая система поверх SQLite
 * Курс: Операционные системы и среды, Лабораторная №8
 *
 * Реализованные операции (§2.2 методички):
 *   getattr, readdir, mkdir, rmdir, create, open,
 *   read, write, truncate, unlink, rename
 *
 * Архитектура (§2.3):
 *   Shell → VFS → FUSE → /dev/fuse → демон → SQLite (fs.db)
 *
 * Инварианты (§2.4):
 *   - Корень имеет id=1, parent_id=NULL
 *   - Имена уникальны в пределах родителя
 *   - size всегда равен длине BLOB
 *   - read за EOF возвращает 0
 *   - rmdir непустого → ENOTEMPTY, mkdir существующего → EEXIST
 *   - read каталога → EISDIR
 *   - write + update size в одной транзакции BEGIN IMMEDIATE
 * ============================================================ */

#define FUSE_USE_VERSION 34

#include <fuse.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sqlite3.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <limits.h>

/* ---------- Глобальные ---------- */
static sqlite3 *db = NULL;
static char db_path[PATH_MAX + 32];

#define MAX_FILE_SIZE (8 * 1024 * 1024)  /* 8 МиБ, §2.3 */

/* ---------- Вспомогательные функции ---------- */

/*
 * Разобрать путь "/a/b/c.txt" на (parent_id, "c.txt").
 * Для "/" возвращает (1, "").
 */
static int lookup_parent(const char *path, char *out_name, size_t name_size) {
    if (path == NULL || out_name == NULL) return -1;

    if (strcmp(path, "/") == 0) {
        out_name[0] = '\0';
        return 1;
    }

    char path_copy[PATH_MAX];
    if (strlen(path) >= sizeof(path_copy)) return -ENAMETOOLONG;
    strncpy(path_copy, path, sizeof(path_copy) - 1);
    path_copy[sizeof(path_copy) - 1] = '\0';

    char *p = path_copy;
    if (*p == '/') p++;

    int current_id = 1;
    char *saveptr = NULL;
    char *token = strtok_r(p, "/", &saveptr);
    char *next_token = NULL;

    while (token != NULL) {
        next_token = strtok_r(NULL, "/", &saveptr);

        if (next_token == NULL) {
            if (strlen(token) >= name_size) return -ENAMETOOLONG;
            strncpy(out_name, token, name_size - 1);
            out_name[name_size - 1] = '\0';
            return current_id;
        }

        char sql[PATH_MAX + 64];
        snprintf(sql, sizeof(sql),
                 "SELECT id FROM nodes "
                 "WHERE name = '%s' AND parent_id = %d AND kind = 'dir'",
                 token, current_id);

        sqlite3_stmt *stmt;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
            return -EIO;
        }
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            current_id = sqlite3_column_int(stmt, 0);
        } else {
            sqlite3_finalize(stmt);
            return -ENOENT;
        }
        sqlite3_finalize(stmt);
        token = next_token;
    }

    return -ENOENT;
}

/* Получить id узла по полному пути, -1 если не найден */
static int lookup_path(const char *path) {
    char name[PATH_MAX];
    int parent_id = lookup_parent(path, name, sizeof(name));
    if (parent_id < 0) return parent_id;
    if (name[0] == '\0') return parent_id;

    char sql[PATH_MAX + 64];
    snprintf(sql, sizeof(sql),
             "SELECT id FROM nodes WHERE name = '%s' AND parent_id = %d",
             name, parent_id);

    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        return -EIO;
    }
    int id = -1;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        id = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return id;
}

/* Заполнить struct stat из строки результата SELECT kind,mode,size */
static void fill_stat(sqlite3_stmt *stmt, struct stat *stbuf) {
    memset(stbuf, 0, sizeof(struct stat));

    const char *kind = (const char *)sqlite3_column_text(stmt, 0);
    int mode = sqlite3_column_int(stmt, 1);
    int size = sqlite3_column_int(stmt, 2);

    stbuf->st_uid = getuid();
    stbuf->st_gid = getgid();
    stbuf->st_size = size;
    stbuf->st_blocks = (size + 511) / 512;
    stbuf->st_blksize = 4096;
    stbuf->st_atime = stbuf->st_mtime = stbuf->st_ctime = time(NULL);

    if (kind && strcmp(kind, "dir") == 0) {
        stbuf->st_mode = S_IFDIR | (mode & 07777);
        stbuf->st_nlink = 2;
    } else {
        stbuf->st_mode = S_IFREG | (mode & 07777);
        stbuf->st_nlink = 1;
    }
}

/* Получить тип узла по id: "file", "dir" или NULL */
static const char *get_node_kind(int id, char *buf, size_t buf_size) {
    char sql[64];
    snprintf(sql, sizeof(sql), "SELECT kind FROM nodes WHERE id = %d", id);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return NULL;
    const char *kind = NULL;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *k = (const char *)sqlite3_column_text(stmt, 0);
        if (k) {
            strncpy(buf, k, buf_size - 1);
            buf[buf_size - 1] = '\0';
            kind = buf;
        }
    }
    sqlite3_finalize(stmt);
    return kind;
}

/* ---------- FUSE операции ---------- */

static void *sqlitefs_init(struct fuse_conn_info *conn, struct fuse_config *cfg) {
    (void) conn; (void) cfg;
    cfg->attr_timeout = 0;
    cfg->entry_timeout = 0;
    cfg->negative_timeout = 0;

    int rc = sqlite3_open(db_path, &db);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "sqlitefs: can't open database '%s': %s\n",
                db_path, sqlite3_errmsg(db));
        return NULL;
    }

    sqlite3_exec(db, "PRAGMA foreign_keys = ON;", NULL, NULL, NULL);
    sqlite3_exec(db, "PRAGMA journal_mode = WAL;", NULL, NULL, NULL);
    sqlite3_exec(db, "PRAGMA synchronous = FULL;", NULL, NULL, NULL);
    sqlite3_exec(db, "PRAGMA busy_timeout = 5000;", NULL, NULL, NULL);

    fprintf(stderr, "sqlitefs: opened %s\n", db_path);
    return NULL;
}

static void sqlitefs_destroy(void *private_data) {
    (void) private_data;
    if (db) { sqlite3_close(db); db = NULL; }
}

/* getattr — §2.2 */
static int sqlitefs_getattr(const char *path, struct stat *stbuf,
                            struct fuse_file_info *fi) {
    (void) fi;

    if (strcmp(path, "/") == 0) {
        memset(stbuf, 0, sizeof(struct stat));
        stbuf->st_mode = S_IFDIR | 0755;
        stbuf->st_nlink = 2;
        stbuf->st_uid = getuid();
        stbuf->st_gid = getgid();
        stbuf->st_size = 0;
        stbuf->st_atime = stbuf->st_mtime = stbuf->st_ctime = time(NULL);
        return 0;
    }

    int id = lookup_path(path);
    if (id < 0) return -ENOENT;

    char sql[64];
    snprintf(sql, sizeof(sql),
             "SELECT kind, mode, size FROM nodes WHERE id = %d", id);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -EIO;

    if (sqlite3_step(stmt) == SQLITE_ROW) {
        fill_stat(stmt, stbuf);
        sqlite3_finalize(stmt);
        return 0;
    }
    sqlite3_finalize(stmt);
    return -ENOENT;
}

/* access — проверка прав (упрощённо, §2.4) */
static int sqlitefs_access(const char *path, int mask) {
    (void) mask;
    if (strcmp(path, "/") == 0) return 0;
    int id = lookup_path(path);
    if (id < 0) return -ENOENT;
    return 0;
}

/* readdir — §2.2 */
static int sqlitefs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                            off_t offset, struct fuse_file_info *fi,
                            enum fuse_readdir_flags flags) {
    (void) offset; (void) fi; (void) flags;

    int id = lookup_path(path);
    if (id < 0) return -ENOENT;

    char kind_buf[16];
    if (!get_node_kind(id, kind_buf, sizeof(kind_buf))) return -ENOENT;
    if (strcmp(kind_buf, "dir") != 0) return -ENOTDIR;

    filler(buf, ".", NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);

    char sql[256];
    snprintf(sql, sizeof(sql),
             "SELECT name FROM nodes WHERE parent_id = %d ORDER BY name", id);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -EIO;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        if (name) filler(buf, name, NULL, 0, 0);
    }
    sqlite3_finalize(stmt);
    return 0;
}

/* mkdir — §2.2, §2.4 */
static int sqlitefs_mkdir(const char *path, mode_t mode) {
    char name[PATH_MAX];
    int parent_id = lookup_parent(path, name, sizeof(name));
    if (parent_id < 0) return parent_id;
    if (name[0] == '\0') return -EINVAL;

    char kind_buf[16];
    if (!get_node_kind(parent_id, kind_buf, sizeof(kind_buf))) return -ENOENT;
    if (strcmp(kind_buf, "dir") != 0) return -ENOTDIR;

    char sql[PATH_MAX + 128];
    snprintf(sql, sizeof(sql),
             "SELECT id FROM nodes WHERE name = '%s' AND parent_id = %d",
             name, parent_id);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -EIO;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return -EEXIST;
    }
    sqlite3_finalize(stmt);

    sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    snprintf(sql, sizeof(sql),
             "INSERT INTO nodes (parent_id, name, kind, mode, size) "
             "VALUES (%d, '%s', 'dir', %d, 0)",
             parent_id, name, (int)(mode & 07777));
    if (sqlite3_exec(db, sql, NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return -EIO;
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    return 0;
}

/* rmdir — §2.2, §2.4 */
static int sqlitefs_rmdir(const char *path) {
    int id = lookup_path(path);
    if (id < 0) return id;
    if (id == 1) return -EBUSY;

    char kind_buf[16];
    if (!get_node_kind(id, kind_buf, sizeof(kind_buf))) return -ENOENT;
    if (strcmp(kind_buf, "dir") != 0) return -ENOTDIR;

    char sql[64];
    snprintf(sql, sizeof(sql),
             "SELECT COUNT(*) FROM nodes WHERE parent_id = %d", id);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -EIO;
    int count = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) count = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    if (count > 0) return -ENOTEMPTY;

    snprintf(sql, sizeof(sql), "DELETE FROM nodes WHERE id = %d", id);
    if (sqlite3_exec(db, sql, NULL, NULL, NULL) != SQLITE_OK) return -EIO;
    return 0;
}

/* create — §2.2 */
static int sqlitefs_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    (void) fi;
    char name[PATH_MAX];
    int parent_id = lookup_parent(path, name, sizeof(name));
    if (parent_id < 0) return parent_id;
    if (name[0] == '\0') return -EINVAL;

    char kind_buf[16];
    if (!get_node_kind(parent_id, kind_buf, sizeof(kind_buf))) return -ENOENT;
    if (strcmp(kind_buf, "dir") != 0) return -ENOTDIR;

    char sql[PATH_MAX + 128];
    snprintf(sql, sizeof(sql),
             "SELECT id FROM nodes WHERE name = '%s' AND parent_id = %d",
             name, parent_id);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -EIO;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return 0;  /* файл уже есть — открываем (O_CREAT без O_EXCL) */
    }
    sqlite3_finalize(stmt);

    sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    snprintf(sql, sizeof(sql),
             "INSERT INTO nodes (parent_id, name, kind, mode, size, data) "
             "VALUES (%d, '%s', 'file', %d, 0, X'')",
             parent_id, name, (int)(mode & 07777));
    if (sqlite3_exec(db, sql, NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return -EIO;
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    return 0;
}

/* open — §2.2 */
static int sqlitefs_open(const char *path, struct fuse_file_info *fi) {
    (void) fi;
    int id = lookup_path(path);
    if (id < 0) return id;

    char kind_buf[16];
    if (!get_node_kind(id, kind_buf, sizeof(kind_buf))) return -ENOENT;
    if (strcmp(kind_buf, "dir") == 0) return -EISDIR;
    return 0;
}

static int sqlitefs_release(const char *path, struct fuse_file_info *fi) {
    (void) path; (void) fi; return 0;
}

static int sqlitefs_flush(const char *path, struct fuse_file_info *fi) {
    (void) path; (void) fi; return 0;
}

/* read — §2.2, §2.4 (возвращает 0 при offset >= size) */
static int sqlitefs_read(const char *path, char *buf, size_t size, off_t offset,
                         struct fuse_file_info *fi) {
    (void) fi;
    if (offset < 0) return -EINVAL;

    int id = lookup_path(path);
    if (id < 0) return id;

    char sql[64];
    snprintf(sql, sizeof(sql),
             "SELECT data, size FROM nodes WHERE id = %d", id);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -EIO;

    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return -ENOENT;
    }

    int file_size = sqlite3_column_int(stmt, 1);
    const unsigned char *data = (const unsigned char *)sqlite3_column_blob(stmt, 0);

    if (offset >= file_size) {
        sqlite3_finalize(stmt);
        return 0;  /* EOF (§2.4) */
    }

    int to_read = (int)size;
    if (offset + to_read > file_size) to_read = file_size - (int)offset;

    if (data && to_read > 0) {
        memcpy(buf, data + offset, to_read);
    } else {
        memset(buf, 0, to_read);
    }

    sqlite3_finalize(stmt);
    return to_read;
}

/* write — §2.2, §2.3 (одна транзакция: BEGIN IMMEDIATE → UPDATE → COMMIT) */
static int sqlitefs_write(const char *path, const char *buf, size_t size,
                          off_t offset, struct fuse_file_info *fi) {
    (void) fi;
    if (offset < 0) return -EINVAL;
    if (offset + (off_t)size > MAX_FILE_SIZE) return -EFBIG;

    int id = lookup_path(path);
    if (id < 0) return id;

    char sql[256];
    snprintf(sql, sizeof(sql), "SELECT data FROM nodes WHERE id = %d", id);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -EIO;

    unsigned char *new_data = NULL;
    int new_size = (int)(offset + (off_t)size);

    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *old = (const unsigned char *)sqlite3_column_blob(stmt, 0);
        int old_len = sqlite3_column_bytes(stmt, 0);
        if (old_len > new_size) new_size = old_len;

        new_data = (unsigned char *)calloc(new_size, 1);
        if (!new_data) { sqlite3_finalize(stmt); return -ENOMEM; }
        if (old && old_len > 0) memcpy(new_data, old, old_len);
    } else {
        new_data = (unsigned char *)calloc(new_size, 1);
        if (!new_data) { sqlite3_finalize(stmt); return -ENOMEM; }
    }
    sqlite3_finalize(stmt);

    memcpy(new_data + offset, buf, size);

    sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    snprintf(sql, sizeof(sql),
             "UPDATE nodes SET data = ?, size = %d, mtime = CURRENT_TIMESTAMP "
             "WHERE id = %d", new_size, id);
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        free(new_data);
        return -EIO;
    }
    sqlite3_bind_blob(stmt, 1, new_data, new_size, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        free(new_data);
        return -EIO;
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    free(new_data);
    return (int)size;
}

/* truncate — §2.2, §2.4
 * ВАЖНО: в FUSE 3 high-level API сигнатура ТРИ аргумента! */
static int sqlitefs_truncate(const char *path, off_t size,
                             struct fuse_file_info *fi) {
    (void) fi;
    if (size < 0) return -EINVAL;
    if (size > MAX_FILE_SIZE) return -EFBIG;

    int id = lookup_path(path);
    if (id < 0) return id;

    char sql[256];
    snprintf(sql, sizeof(sql), "SELECT data FROM nodes WHERE id = %d", id);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -EIO;

    unsigned char *new_data = (unsigned char *)calloc(size > 0 ? size : 1, 1);
    if (!new_data) { sqlite3_finalize(stmt); return -ENOMEM; }

    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *old = (const unsigned char *)sqlite3_column_blob(stmt, 0);
        int old_len = sqlite3_column_bytes(stmt, 0);
        int copy_len = (int)size < old_len ? (int)size : old_len;
        if (old && copy_len > 0) memcpy(new_data, old, copy_len);
    }
    sqlite3_finalize(stmt);

    sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    snprintf(sql, sizeof(sql),
             "UPDATE nodes SET data = ?, size = %d, mtime = CURRENT_TIMESTAMP "
             "WHERE id = %d", (int)size, id);
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        free(new_data);
        return -EIO;
    }
    sqlite3_bind_blob(stmt, 1, new_data, (int)size, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        free(new_data);
        return -EIO;
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    free(new_data);
    return 0;
}

/* unlink — §2.2 */
static int sqlitefs_unlink(const char *path) {
    int id = lookup_path(path);
    if (id < 0) return id;
    if (id == 1) return -EBUSY;

    char kind_buf[16];
    if (!get_node_kind(id, kind_buf, sizeof(kind_buf))) return -ENOENT;
    if (strcmp(kind_buf, "dir") == 0) return -EISDIR;

    char sql[64];
    snprintf(sql, sizeof(sql), "DELETE FROM nodes WHERE id = %d", id);
    if (sqlite3_exec(db, sql, NULL, NULL, NULL) != SQLITE_OK) return -EIO;
    return 0;
}

/* rename — §2.2 (+3 балла). Сигнатура FUSE 3: 3 аргумента */
static int sqlitefs_rename(const char *from, const char *to, unsigned int flags) {
    if (flags != 0) return -EINVAL;

    int id_from = lookup_path(from);
    if (id_from < 0) return id_from;
    if (id_from == 1) return -EBUSY;

    char name_to[PATH_MAX];
    int parent_to = lookup_parent(to, name_to, sizeof(name_to));
    if (parent_to < 0) return parent_to;
    if (name_to[0] == '\0') return -EINVAL;

    char kind_buf[16];
    if (!get_node_kind(parent_to, kind_buf, sizeof(kind_buf))) return -ENOENT;
    if (strcmp(kind_buf, "dir") != 0) return -ENOTDIR;

    char sql[PATH_MAX + 128];
    snprintf(sql, sizeof(sql),
             "SELECT id FROM nodes WHERE name = '%s' AND parent_id = %d",
             name_to, parent_to);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -EIO;
    int existing_id = -1;
    if (sqlite3_step(stmt) == SQLITE_ROW) existing_id = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    if (existing_id > 0 && existing_id != id_from) {
        char target_kind[16];
        if (get_node_kind(existing_id, target_kind, sizeof(target_kind)) &&
            strcmp(target_kind, "dir") == 0) {
            return -ENOTEMPTY;
        }
        snprintf(sql, sizeof(sql), "DELETE FROM nodes WHERE id = %d", existing_id);
        sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
        if (sqlite3_exec(db, sql, NULL, NULL, NULL) != SQLITE_OK) {
            sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
            return -EIO;
        }
        sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    }

    sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    snprintf(sql, sizeof(sql),
             "UPDATE nodes SET name = '%s', parent_id = %d, "
             "mtime = CURRENT_TIMESTAMP WHERE id = %d",
             name_to, parent_to, id_from);
    if (sqlite3_exec(db, sql, NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return -EIO;
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    return 0;
}

/* statfs — для df */
static int sqlitefs_statfs(const char *path, struct statvfs *stbuf) {
    (void) path;
    memset(stbuf, 0, sizeof(struct statvfs));
    stbuf->f_bsize = 4096;
    stbuf->f_frsize = 4096;
    stbuf->f_blocks = MAX_FILE_SIZE / 4096;
    stbuf->f_bfree = MAX_FILE_SIZE / 4096;
    stbuf->f_bavail = MAX_FILE_SIZE / 4096;
    stbuf->f_files = 1000000;
    stbuf->f_ffree = 1000000;
    stbuf->f_namemax = 255;  /* f_namemax, НЕ f_namelen! */
    return 0;
}

/* ---------- Таблица операций ---------- */
/* В FUSE 3 high-level API НЕТ: setattr, ftruncate, readlink */
static struct fuse_operations sqlitefs_oper = {
    .init      = sqlitefs_init,
    .destroy   = sqlitefs_destroy,
    .getattr   = sqlitefs_getattr,
    .access    = sqlitefs_access,
    .readdir   = sqlitefs_readdir,
    .mkdir     = sqlitefs_mkdir,
    .rmdir     = sqlitefs_rmdir,
    .create    = sqlitefs_create,
    .open      = sqlitefs_open,
    .release   = sqlitefs_release,
    .flush     = sqlitefs_flush,
    .read      = sqlitefs_read,
    .write     = sqlitefs_write,
    .truncate  = sqlitefs_truncate,   /* 3 аргумента: path, size, fi */
    .unlink    = sqlitefs_unlink,
    .rename    = sqlitefs_rename,     /* 3 аргумента: from, to, flags */
    .statfs    = sqlitefs_statfs,
};

/* ---------- main ---------- */
int main(int argc, char *argv[]) {
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        fprintf(stderr, "sqlitefs: getcwd failed\n");
        return 1;
    }
    snprintf(db_path, sizeof(db_path), "%s/fs.db", cwd);
    fprintf(stderr, "sqlitefs: using database %s\n", db_path);

    return fuse_main(argc, argv, &sqlitefs_oper, NULL);
}