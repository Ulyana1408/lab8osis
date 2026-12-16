
# Лабораторная №8: FUSE + SQLite, S3 Benchmark, Hybrid Storage

## Задание 1. FUSE-ФС на SQLite (40 баллов)

### Сборка

### Запуск

### Автотесты (12 шт., §2.5)

### Архитектура
Shell → VFS → FUSE → /dev/fuse → демон → SQLite (fs.db)

### Реализованные операции (§2.2)
getattr, readdir, mkdir, rmdir, create, open, read, write, truncate, unlink, rename

### Инварианты (§2.4)
- Корень id=1, parent_id=NULL
- Уникальность имён (UNIQUE constraint)
- size == length(BLOB)
- read за EOF → 0
- rmdir непустого → ENOTEMPTY
- mkdir существующего → EEXIST
- read каталога → EISDIR
- write+size в одной транзакции BEGIN IMMEDIATE → COMMIT

### PRAGMA (§2.3)
foreign_keys=ON, journal_mode=WAL, synchronous=FULL, busy_timeout=5000

### Ограничения
- Макс. размер файла 8 МиБ (BLOB целиком)
- Права упрощённо (st_uid/st_gid = текущий пользователь)
- Кэш отключён через cfg->attr_timeout=0
