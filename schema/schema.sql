-- prodb schema v1
-- 项目索引库：让 AI 一条 SQL 问出「哪个项目在哪、干什么、怎么用、什么逻辑」
-- 约定：所有时间 ISO8601 本地时间 'YYYY-MM-DDTHH:MM:SS'
-- 约定：path 一律正斜杠、无尾斜杠、盘符大写（norm_path 负责）

PRAGMA foreign_keys = ON;

-- ───────────────────────── L1：项目卡片 ─────────────────────────
CREATE TABLE IF NOT EXISTS project (
  id            INTEGER PRIMARY KEY,
  path          TEXT    NOT NULL UNIQUE,          -- 规范绝对路径（本机绝对路径，正斜杠、无尾斜杠）
  name          TEXT    NOT NULL,                 -- 识别名 maaproject
  kind          TEXT,                             -- game|web|engine|datapack|decompiled|doc|tool|lib|other
  purpose       TEXT,                             -- 一句话：干什么的
  status        TEXT    NOT NULL DEFAULT 'active',-- active|archived|dead|template|backup|deleted
  maturity      TEXT,                             -- poc|alpha|beta|stable
  lang          TEXT,                             -- 主语言 csv，按字节排序 "cpp,cs,py"
  loc           INTEGER NOT NULL DEFAULT 0,       -- 代码行数（扫描）
  file_count    INTEGER NOT NULL DEFAULT 0,
  size_mb       REAL    NOT NULL DEFAULT 0,
  git_remote    TEXT,
  git_branch    TEXT,
  git_head      TEXT,
  has_git       INTEGER NOT NULL DEFAULT 0,
  is_backup_of  INTEGER REFERENCES project(id) ON DELETE SET NULL, -- 派生副本指向本体
  how_to_run    TEXT,                             -- 怎么跑（人/AI 摘要）
  key_logic     TEXT,                             -- 核心逻辑（旧的笼统字段，保留兼容）
  design_intent TEXT,                             -- 设计意图：为什么这么做、关键取舍
  architecture  TEXT,                             -- 系统构造：分层/模块边界/数据流
  product_logic TEXT,                             -- 产品逻辑：玩法闭环、业务流程、规则
  gotchas       TEXT,                             -- 坑
  summary       TEXT,                             -- 一句话摘要（MCP upsert 用，可选）
  top_dirs      TEXT,                             -- 一级子目录 csv（扫描）
  build_files   TEXT,                             -- 构建/配置文件相对路径 csv（扫描）
  entry_candidates TEXT,                          -- 疑似入口文件相对路径 csv（扫描）
  origin        TEXT    NOT NULL DEFAULT 'scan',  -- scan|human|ai  —— 这张卡片谁写的
  confidence    REAL    NOT NULL DEFAULT 0,       -- 0..1，AI 自评可信度
  verified      INTEGER NOT NULL DEFAULT 0,       -- 人工核验过（AI 不许改这个字段）
  last_scan     TEXT,
  last_touch    TEXT,                             -- 文件最后修改时间
  created_at    TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%S','now','localtime')),
  updated_at    TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%S','now','localtime'))
);
CREATE INDEX IF NOT EXISTS idx_project_status ON project(status);
CREATE INDEX IF NOT EXISTS idx_project_kind   ON project(kind);
CREATE INDEX IF NOT EXISTS idx_project_backup ON project(is_backup_of);
CREATE INDEX IF NOT EXISTS idx_project_name   ON project(name);
CREATE INDEX IF NOT EXISTS idx_project_touch  ON project(last_touch);
CREATE INDEX IF NOT EXISTS idx_project_updated ON project(updated_at);

-- ───────────────────────── 别名：一个项目多种叫法 ─────────────────────────
CREATE TABLE IF NOT EXISTS project_alias (
  id         INTEGER PRIMARY KEY,
  project_id INTEGER NOT NULL REFERENCES project(id) ON DELETE CASCADE,
  alias      TEXT    NOT NULL,
  source     TEXT    NOT NULL DEFAULT 'human',    -- human|ai|dirname|git
  UNIQUE(project_id, alias)
);
CREATE INDEX IF NOT EXISTS idx_alias ON project_alias(alias);

-- ───────────────────────── 标签 ─────────────────────────
CREATE TABLE IF NOT EXISTS tag (
  id   INTEGER PRIMARY KEY,
  name TEXT NOT NULL UNIQUE
);

CREATE TABLE IF NOT EXISTS project_tag (
  project_id INTEGER NOT NULL REFERENCES project(id) ON DELETE CASCADE,
  tag_id     INTEGER NOT NULL REFERENCES tag(id)     ON DELETE CASCADE,
  weight     REAL    NOT NULL DEFAULT 1.0,
  source     TEXT    NOT NULL DEFAULT 'ai',
  PRIMARY KEY(project_id, tag_id)
);

-- ───────────────────────── 关键词（AI 批量生成的产线） ─────────────────────────
CREATE TABLE IF NOT EXISTS keyword (
  id         INTEGER PRIMARY KEY,
  project_id INTEGER NOT NULL REFERENCES project(id) ON DELETE CASCADE,
  term        TEXT    NOT NULL,
  weight      REAL    NOT NULL DEFAULT 1.0,
  source      TEXT    NOT NULL DEFAULT 'ai',      -- ai|human|scan
  created_at  TEXT    NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%S','now','localtime')),
  UNIQUE(project_id, term)
);
CREATE INDEX IF NOT EXISTS idx_keyword_term ON keyword(term);

-- ───────────────────────── 入口/用法（怎么用，结构化证据） ─────────────────────────
CREATE TABLE IF NOT EXISTS entry_point (
  id         INTEGER PRIMARY KEY,
  project_id INTEGER NOT NULL REFERENCES project(id) ON DELETE CASCADE,
  kind       TEXT    NOT NULL,                  -- run|build|test|entry|doc|config|tool
  label      TEXT,
  command    TEXT,                              -- 可复现命令
  target     TEXT,                              -- 相对路径
  note       TEXT,
  evidence   TEXT,                              -- "README.md:42"
  source     TEXT    NOT NULL DEFAULT 'scan'
);
CREATE INDEX IF NOT EXISTS idx_entry_project ON entry_point(project_id);

-- ───────────────────────── L2：模块（按需，不全量） ─────────────────────────
CREATE TABLE IF NOT EXISTS module (
  id         INTEGER PRIMARY KEY,
  project_id INTEGER NOT NULL REFERENCES project(id) ON DELETE CASCADE,
  rel_path   TEXT    NOT NULL,
  role       TEXT,                              -- src|test|docs|asset|build|vendor
  summary    TEXT,                              -- 一句话：这个子系统负责什么
  design_note TEXT,                             -- 设计要点：职责边界、关键取舍、对外契约
  loc        INTEGER NOT NULL DEFAULT 0,
  UNIQUE(project_id, rel_path)
);

-- ───────────────────────── 证据（每个断言可追溯） ─────────────────────────
CREATE TABLE IF NOT EXISTS evidence (
  id          INTEGER PRIMARY KEY,
  project_id  INTEGER NOT NULL REFERENCES project(id) ON DELETE CASCADE,
  field       TEXT,                             -- purpose|how_to_run|key_logic
  source_path TEXT,
  source_line INTEGER,
  quote       TEXT,
  created_at  TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%S','now','localtime'))
);
CREATE INDEX IF NOT EXISTS idx_evidence_project ON evidence(project_id);

-- ───────────────────────── 关系（派生/依赖/同源） ─────────────────────────
CREATE TABLE IF NOT EXISTS project_relation (
  id     INTEGER PRIMARY KEY,
  src_id INTEGER NOT NULL REFERENCES project(id) ON DELETE CASCADE,
  dst_id INTEGER NOT NULL REFERENCES project(id) ON DELETE CASCADE,
  kind   TEXT    NOT NULL,                      -- backup_of|fork_of|depends_on|same_as|part_of
  note   TEXT,
  UNIQUE(src_id, dst_id, kind)
);

-- ───────────────────────── 扫描记录（幂等/增量） ─────────────────────────
CREATE TABLE IF NOT EXISTS scan_run (
  id              INTEGER PRIMARY KEY,
  started_at      TEXT NOT NULL,
  finished_at     TEXT,
  root            TEXT NOT NULL,
  projects_seen   INTEGER NOT NULL DEFAULT 0,
  projects_added  INTEGER NOT NULL DEFAULT 0,
  projects_updated INTEGER NOT NULL DEFAULT 0,
  projects_skipped INTEGER NOT NULL DEFAULT 0,
  errors          INTEGER NOT NULL DEFAULT 0,
  note            TEXT
);

-- ───────────────────────── AI 任务（批量生成断点续跑 + 成本） ─────────────────────────
CREATE TABLE IF NOT EXISTS ai_job (
  id           INTEGER PRIMARY KEY,
  project_id   INTEGER REFERENCES project(id) ON DELETE CASCADE,
  kind         TEXT    NOT NULL,                -- summary|keywords|howto|infer
  status       TEXT    NOT NULL DEFAULT 'pending', -- pending|running|done|failed|skipped
  model        TEXT,
  prompt_hash  TEXT,
  resp_excerpt TEXT,
  tokens_in    INTEGER,
  tokens_out   INTEGER,
  error        TEXT,
  created_at   TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%S','now','localtime')),
  finished_at  TEXT
);
CREATE INDEX IF NOT EXISTS idx_aijob ON ai_job(project_id, kind, status);

-- ───────────────────────── 笔记/教训 ─────────────────────────
CREATE TABLE IF NOT EXISTS note (
  id         INTEGER PRIMARY KEY,
  project_id INTEGER REFERENCES project(id) ON DELETE CASCADE,
  body       TEXT NOT NULL,
  tags       TEXT,
  created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%S','now','localtime'))
);
CREATE INDEX IF NOT EXISTS idx_note_project ON note(project_id);
CREATE INDEX IF NOT EXISTS idx_note_created ON note(created_at);

-- ───────────────────────── 检索层：FTS5（bigram 预处理后入库） ─────────────────────────
-- 每行 rowid = project.id，由应用层在同一事务内重建（db::reindex_fts）
-- 注意：入库的是 bigram_index() 切好的文本，不是原文
CREATE VIRTUAL TABLE IF NOT EXISTS project_fts USING fts5(
  name, purpose, tags, keywords, modules, design, arch, plogic,
  how_run, key_logic, gotchas, aliases,
  tokenize = 'unicode61'
);

-- 视图：AI 一眼看全的卡片
CREATE VIEW IF NOT EXISTS v_card AS
SELECT p.id, p.name, p.path, p.kind, p.purpose, p.status,
       (SELECT group_concat(name, ',') FROM tag t JOIN project_tag pt ON pt.tag_id=t.id
         WHERE pt.project_id=p.id) AS tags,
       p.lang, p.loc, p.how_to_run, p.key_logic,
       (SELECT group_concat(alias, ',') FROM project_alias WHERE project_id=p.id) AS aliases,
       p.updated_at
  FROM project p;

-- ───────────────────────── L3：符号索引（类/函数/接口，精确到 文件:行） ─────────────────────────
CREATE TABLE IF NOT EXISTS symbol (
  id         INTEGER PRIMARY KEY,
  project_id INTEGER NOT NULL REFERENCES project(id) ON DELETE CASCADE,
  file       TEXT    NOT NULL,          -- 相对项目根
  line       INTEGER NOT NULL,
  kind       TEXT    NOT NULL,          -- class|struct|interface|enum|func|method|type
  name       TEXT    NOT NULL,
  container  TEXT,                      -- 所属类/命名空间
  sig        TEXT                       -- 原始行片段
);
CREATE INDEX IF NOT EXISTS idx_symbol_name    ON symbol(name);
CREATE INDEX IF NOT EXISTS idx_symbol_project ON symbol(project_id);
CREATE INDEX IF NOT EXISTS idx_symbol_file    ON symbol(project_id, file);

-- ───────────────────────── 自由文本兜底（结构化不了的，先记下来能搜到） ─────────────────────────
-- note 表主体已在上面定义；这里加检索层，rowid = note.id
CREATE VIRTUAL TABLE IF NOT EXISTS note_fts USING fts5(body, tags, tokenize='unicode61');
