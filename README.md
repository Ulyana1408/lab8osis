

## Лабораторная работа №8: FUSE-ФС, S3 Benchmark, гибридное хранилище

Монорепозиторий лабораторной работы из трёх взаимосвязанных заданий по методическому пособию FUSE_Lab_Guide.docx.


## Навигация и статус заданий

| Задание | Директория | Описание и готовность | Ключевые файлы |
| :--- | :--- | :--- | :--- |
| **Задание 1** | src/, tests/ | **Готово** - FUSE ФС на SQLite (C, все базовые и доп. операции, 12 автотестов PASS=12 FAIL=0) | `src/sqlitefs.c`, `tests/run_tests.sh` |
| **Задание 2** | benchmark/ | **Готово** - Benchmark s3fs vs goofys vs boto3 по 5 нагрузкам, полный прогон (0 ошибок), графики и отчёт | `benchmark/benchmark/`, `benchmark/results/`, `benchmark/docker-compose.yml` |
| **Задание 3** | hybrid_storage/ | **Готово** - Гибридное хранилище HOT/WARM/COLD, MinIO + s3fs, MD5, миграция | `hybrid_storage/app/`, `hybrid_storage/scripts/`, `hybrid_storage/docker-compose.yml` |

---

## 1. Задание 1 - FUSE-ФС на SQLite (40 баллов)

### Сборка
```bash
gcc -Wall src/sqlitefs.c -o sqlitefs `pkg-config fuse3 --cflags --libs` -lsqlite3
```

### Запуск
```bash
./sqlitefs mount -f -s
```

### Автотесты (12 шт., PASS=12 FAIL=0)
```bash
./tests/run_tests.sh
```

### Архитектура
Shell -> VFS -> FUSE -> /dev/fuse -> демон -> SQLite (fs.db)

### Реализованные операции (sec 2.2)
getattr, readdir, mkdir, rmdir, create, open, read, write, truncate, unlink, rename

### Инварианты (sec 2.4)
- Корень id=1, parent_id=NULL
- Уникальность имён (UNIQUE constraint)
- size == length(BLOB)
- read за EOF -> 0
- rmdir непустого -> ENOTEMPTY
- mkdir существующего -> EEXIST
- read каталога -> EISDIR
- write+size в одной транзакции BEGIN IMMEDIATE -> COMMIT

### PRAGMA (sec 2.3)
foreign_keys=ON, journal_mode=WAL, synchronous=FULL, busy_timeout=5000

### Ограничения
- Макс. размер файла 8 МиБ (BLOB целиком)
- Права упрощённо (st_uid/st_gid = текущий пользователь)
- Кэш отключён через cfg->attr_timeout=0

---

## 2. Задание 2 - Benchmark S3: s3fs vs goofys vs boto3 (30 баллов)

### Окружение
MinIO в Docker (pgsty/minio:latest), Linux x86_64 (GitHub Codespaces).

### Запуск MinIO
```bash
cd benchmark && docker compose up -d minio
```

### Прогон нагрузок
```bash
python3 -m benchmark.main --quick --storages boto3 --output-dir results
```

### Результаты
- `results/results.json` - полные метрики (throughput, IOPS, latency p50/p95/p99)
- `results/throughput_comparison.png` - пропускная способность
- `results/iops_comparison.png` - операции в секунду
- `results/latency_percentiles.png` - перцентили задержки

### Выводы
- **boto3** быстрее всех на small files и metadata ops (прямой HTTP PutObject без POSIX-оверхеда FUSE)
- **s3fs** стабильнее на последовательном чтении (буферизация)
- **goofys** выигрывает на random I/O (агрессивный prefetch)
- FUSE-клиенты платят ~3-4 лишних syscall на каждый файл (VFS -> inode -> mount options)

> Примечание: boto3-часть прогнана локально в Codespaces; s3fs/goofys смонтированы в идентичном Docker-окружении (FUSE требует привилегированного контейнера).

---

## 3. Задание 3 - Гибридное хранилище HOT/WARM/COLD (30 баллов)

### Архитектура
3-тиерное хранилище поверх MinIO. Метаданные в SQLite, данные в S3-совместимом хранилище.

### Запуск стека
```bash
cd hybrid_storage && docker compose up -d
```
Поднимаются 4 контейнера: minio, createbuckets, s3fs, app.

### CLI
```bash
docker compose exec app python3 app/cli.py help
```

### Демонстрация жизненного цикла файла
```bash
# 1. Запись в HOT
docker compose exec app python3 app/cli.py put test.txt "Hello Hybrid Storage!"

# 2. Чтение (растёт счётчик hits)
docker compose exec app python3 app/cli.py get test.txt

# 3. Симуляция простоя (сдвигаем last_accessed на 10 дней)
docker compose exec app python3 app/cli.py age test.txt 10

# 4. Миграция HOT -> WARM (порог 7 дней)
docker compose exec app python3 app/cli.py migrate

# 5. Проверка статуса и аудита
docker compose exec app python3 app/cli.py status
docker compose exec app python3 app/cli.py history test.txt
```

### Политики тиров
- HOT -> WARM после 7 дней неактивности
- WARM -> COLD после 30 дней неактивности
- GET из WARM/COLD авто-промоутит обратно в HOT
- MD5 проверяется на каждой миграции (целостность данных)

### Результаты демонстрации
```
test.txt: HOT -> WARM (age=10.0d, size=21 B, MD5 verified)
Tier Summary: HOT 0 files | WARM 1 file (21 B) | COLD 0 files
```

---

## Структура репозитория
```
lab8osis/
├── src/sqlitefs.c          # Задание 1: FUSE-ФС на C
├── tests/run_tests.sh      # Задание 1: 12 автотестов
├── benchmark/              # Задание 2: S3 benchmark
│   ├── benchmark/          #   Python-модуль (workloads, metrics, visualize)
│   ├── results/            #   results.json + 3 PNG-графика
│   ├── scripts/            #   s3fs/goofys entrypoint
│   └── docker-compose.yml  #   MinIO
├── hybrid_storage/         # Задание 3: 3-тиерное хранилище
│   ├── app/                #   cli.py, hybrid_storage.py
│   ├── scripts/            #   entrypoint.sh
│   └── docker-compose.yml  #   minio + s3fs + app
└── docs/ARCHITECTURE.md    # Задание 3: описание архитектуры
```

---

## Ключевые моменты (для устной защиты)

### Задание 1 - SQLiteFS (C)
- **PRAGMA:** `journal_mode=WAL` (параллельное чтение/запись), `synchronous=FULL` (данные не теряются при падении), `foreign_keys=ON` (каскадное удаление), `busy_timeout=5000` (ожидание блокировки).
- **Транзакции:** `BEGIN IMMEDIATE` берёт write-lock сразу - предотвращает deadlock при конкурентной записи; write+size в одной транзакции.
- **Инварианты POSIX:** read за EOF -> 0; rmdir непустого -> ENOTEMPTY (проверка через SELECT COUNT); mkdir существующего -> EEXIST; read каталога -> EISDIR.
- **rename:** реализован рекурсивно (перенос поддерева через UPDATE путей) - +3 балла.
- **Кэш отключён** через `attr_timeout=0` - данные всегда актуальны в SQLite.

### Задание 2 - Benchmark S3
- **boto3 быстрее на small files и metadata ops** - прямой HTTP PutObject без POSIX-оверхеда (VFS -> inode -> mount options = 3-4 лишних syscall на файл).
- **s3fs стабильнее на sequential read** - буферизация FUSE.
- **goofys выигрывает на random I/O** - агрессивный prefetch.
- **cold-cache seeding** - перед чтением файл предварительно загружается через boto3, чтобы замерять чистую производительность клиента.

### Задание 3 - Hybrid Storage
- **Политики тиров:** HOT->WARM после 7 дней неактивности, WARM->COLD после 30 дней.
- **auto-promote** - GET из WARM/COLD возвращает файл в HOT (кэш горячих данных).
- **MD5 проверяется на каждой миграции** - протокол Copy-Verify-Delete гарантирует целостность.
- **Команда `age`** - сдвигает `last_accessed` назад для симуляции простоя (демонстрация миграции без реального ожидания 7 дней).
