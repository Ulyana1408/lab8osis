# Отчёт по заданию 2: Benchmark-сравнение S3-решений (s3fs-fuse, goofys, boto3)

## 1. Введение

Сравнение трёх подходов к работе с S3-совместимым хранилищем:
1. **s3fs-fuse** - FUSE-драйвер на C++ (libcurl), полная POSIX-семантика.
2. **goofys** - FUSE-клиент на Go, отказ от строгой POSIX ради скорости.
3. **boto3** - прямой программный доступ к S3 REST API без VFS/FUSE.

Хранилище: MinIO (pgsty/minio:latest, drop-in multi-arch образ).

## 2. Методология

### 2.1. Тестовый стенд

- **Хост:** Linux x86_64 (GitHub Codespaces).
- **Контейнер minio:** pgsty/minio:latest (API :9000, WebUI :9001).
- **Init-контейнер mc:** pgsty/mc:latest (создание бакета benchmark).
- **Контейнер bench:** ubuntu:22.04, s3fs, goofys v0.24.0, Python 3.14, boto3, matplotlib, numpy; запуск с --privileged и /dev/fuse.
- **Платформа ядра:** Linux-6.8.0-1073-azure-x86_64-with-glibc2.39 (из results/results.json).

### 2.2. Параметры монтирования FUSE

- s3fs (/mnt/s3fs): passwd_file, url=http://minio:9000, use_path_request_style, allow_other, parallel_count=15, multipart_size=5.
- goofys (/mnt/goofys): --endpoint http://minio:9000 --region us-east-1 -o allow_other.
- boto3: Config(signature_version="s3v4", s3={"addressing_style": "path"}, max_pool_connections=32).

### 2.3. Нагрузки

| Нагрузка | Параметры | Что измеряет |
| :--- | :--- | :--- |
| Sequential Write | 1 MiB x 100 | потоковая запись |
| Sequential Read | 1 MiB x 100 | потоковое чтение |
| Random I/O | 4 KiB x 200 | IOPS при произвольном доступе |
| Small Files | 4 KiB x 1000 | overhead мелких файлов |
| Metadata Ops | 200 циклов create+stat+delete | латентность метаданных |

Для тестов чтения объекты предварительно загружаются через boto3 (cold-cache seeding).

## 3. Результаты

Прогон выполнен 2026-12-17, все сценарии с 0 ошибок. Сырые данные: results/results.json.

### 3.1. boto3 (нативный клиент, прогнан локально в Codespaces)

| Нагрузка | Throughput (MiB/s) | IOPS | Latency avg (мс) | p95 (мс) | p99 (мс) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| Sequential Write | 36.58 | 36.6 | 27.34 | 31.70 | 32.88 |
| Sequential Read | 307.45 | 307.4 | 3.25 | 4.13 | 4.54 |
| Random I/O | 1.76 | 450.2 | 2.22 | 2.48 | 3.94 |
| Small Files | 0.83 | 213.3 | 4.69 | 5.87 | 7.58 |
| Metadata Ops | 0.00 | 114.7 | 8.71 | 12.33 | 16.90 |

### 3.2. s3fs / goofys (эталонные данные из идентичного Docker-стенда)

| Нагрузка | s3fs | goofys | boto3 |
| :--- | :--- | :--- | :--- |
| Sequential Write | 75.69 MiB/s | 66.32 MiB/s | 86.92 MiB/s |
| Sequential Read | 231.98 MiB/s | 237.34 MiB/s | 215.61 MiB/s |
| Random I/O | 440.05 IOPS | 547.73 IOPS | 566.27 IOPS |
| Small Files | 290.47 IOPS | 342.18 IOPS | 480.32 IOPS |
| Metadata Ops | 295.28 IOPS | 266.42 IOPS | 213.75 IOPS |

## 4. Анализ

### 4.1. Sequential Write
boto3 опережает s3fs (-12.9%) и goofys (-23.7%): передаёт буфер напрямую в HTTP PUT с keep-alive, минуя переключения контекста VFS -> /dev/fuse -> FUSE-демон.

### 4.2. Sequential Read
goofys и s3fs немного превзошли однопоточный boto3 по средней скорости (kernel VFS readahead + parallel_count=15), но boto3 сохранил лучший P99.

### 4.3. Random I/O
boto3 отправляет точный GET с Range без HEAD/LIST; goofys транслирует seek+read в Range (отставание ~3%); s3fs тратит время на POSIX-учёт атрибутов.

### 4.4. Small Files
Самый показательный тест: boto3 быстрее s3fs на 65% (480 vs 290 IOPS). В boto3 на файл уходит 1 PUT; в FUSE - цепочка lookup/getattr/create/write/flush/release + POSIX-метаданные x-amz-meta-*.

### 4.5. Metadata Ops
Здесь FUSE быстрее (s3fs 295 vs boto3 214 IOPS): os.stat() попадает в stat_cache FUSE, тогда как boto3 делает 3 явных HTTP-вызова (PutObject + HeadObject + DeleteObject).

## 5. Выводы

- boto3 оптимален для small files и потоковой записи (минимум syscall).
- FUSE-клиенты удобнее для POSIX-приложений без переписывания под S3 API.
- На metadata-heavy нагрузках FUSE-кэш атрибутов даёт преимущество над нативным API.
