PRAGMA journal_mode = WAL;
PRAGMA synchronous = NORMAL;

CREATE TABLE IF NOT EXISTS module_deps (
    upper_module TEXT NOT NULL,
    lower_module TEXT NOT NULL,
    instances    INTEGER NOT NULL,
    PRIMARY KEY (upper_module, lower_module)
) WITHOUT ROWID;

CREATE TABLE IF NOT EXISTS module_analysis (
    module           TEXT PRIMARY KEY,
    status           TEXT NOT NULL,
    analyzer_version TEXT NOT NULL,
    started_at       TEXT NOT NULL,
    finished_at      TEXT NOT NULL,
    duration_ms      INTEGER NOT NULL,
    direct_children  INTEGER NOT NULL,
    input_digest     TEXT NOT NULL,
    result_json      TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS meta (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);