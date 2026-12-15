PRAGMA foreign_keys = ON;
PRAGMA journal_mode = WAL;
PRAGMA synchronous = FULL;
PRAGMA busy_timeout = 5000;

CREATE TABLE IF NOT EXISTS nodes (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    parent_id INTEGER,
    name TEXT NOT NULL,
    kind TEXT CHECK(kind IN ('file', 'dir')) NOT NULL,
    mode INTEGER DEFAULT 420,          -- 0644 = 420 (десятичное)
    size INTEGER DEFAULT 0,
    data BLOB,
    ctime DATETIME DEFAULT CURRENT_TIMESTAMP,
    mtime DATETIME DEFAULT CURRENT_TIMESTAMP,
    UNIQUE(parent_id, name),
    FOREIGN KEY(parent_id) REFERENCES nodes(id) ON DELETE CASCADE
);

CREATE INDEX IF NOT EXISTS idx_nodes_parent ON nodes(parent_id);

-- Корень: 0755 = 493 (десятичное)
INSERT OR IGNORE INTO nodes (id, parent_id, name, kind, mode, size)
VALUES (1, NULL, '/', 'dir', 493, 0);
