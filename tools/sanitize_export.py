#!/usr/bin/env python3
"""脱敏导出 / 就地脱敏：把本地 prodb 数据变成可以对外发布的东西。

两条通道：

  1) 导出脱敏数据库（默认）
        python tools/sanitize_export.py --out dist/prodb.public.db
     复制 schema + 全部业务行，逐字段脱敏后重建 FTS（project_fts 交给 prodb reindex，
     note_fts 用与 src/textproc.cpp 一致的 bigram 重建），最后自检「0 命中」。
     符号表默认截断到 --max-symbols（默认 5000）；要全量就 --max-symbols 0。

  2) 就地脱敏仓库里的文本文件
        python tools/sanitize_export.py --scrub . --apply           # 改
        python tools/sanitize_export.py --scrub .                 # 只看会改什么
     只碰 --ext 里列的扩展名（默认 md,json,py,sh,html,yml,yaml），不碰 .git / data / vendor。

替换规则（两条通道共用，幂等）：
    F:/Project、F:/gameProject      -> <PROJECT_ROOT>
    F:/app/office/hermes            -> <HERMES_HOME>
    F:/app/Tool                    -> <TOOLS_HOME>
    C:/Users/<用户名>、/c/Users/…    -> <USER_HOME>
    其它盘符绝对路径                 -> <LOCAL_PATH>
    192.168.x.x / 10.x.x.x / 172.16-31.x.x -> <LAN_HOST>
    个人账号名（frostnova、霜印繁星喵…）    -> <user>
    git_remote 的 owner              -> <owner>

退出码：0 = 干净；1 = 自检仍发现敏感词（此时不要发布）；2 = 用法/运行错误。
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import sqlite3
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent          # 仓库根
SCHEMA = ROOT / "schema" / "schema.sql"
DEFAULT_SRC = ROOT / "data" / "prodb.db"
PRODB_EXE = ROOT / "build" / "prodb.exe"

# ── 账号/环境名：把自己的标识换成占位符（大小写不敏感） ──
PERSONAL = [
    "frostnova-4ever", "frostnova", "FROSTNOVA",
    "霜印繁星喵", "3500531428@qq.com", "3500531428",
]

# ── 路径根：按长度降序替换，先具体后笼统 ──
# 前缀断言 (?<![A-Za-z0-9+.-]) 是必须的：否则 https:// 里的 "s:/" 会被当成盘符路径吃掉
DRV = r"(?<![A-Za-z0-9+.\-])"
ROOT_MAP = [
    (re.compile(DRV + r"(?:F|E|D):[\\/]Project[\\/]?", re.I), "<PROJECT_ROOT>/"),
    (re.compile(DRV + r"[\\/][fFeEdD][\\/]Project[\\/]?", re.I), "<PROJECT_ROOT>/"),
    (re.compile(DRV + r"(?:F|E|D):[\\/]gameProject[\\/]?", re.I), "<PROJECT_ROOT>/"),
    (re.compile(DRV + r"(?:F|E|D):[\\/]app[\\/]office[\\/]hermes[\\/]?", re.I), "<HERMES_HOME>/"),
    (re.compile(DRV + r"(?:F|E|D):[\\/]app[\\/]Tool[\\/]?", re.I), "<TOOLS_HOME>/"),
    (re.compile(DRV + r"[A-Za-z]:[\\/](?:Users|用户)[\\/][^\\/\s\"'<>|;,)）]+[\\/]?", re.I), "<USER_HOME>/"),
    (re.compile(DRV + r"[\\/][cC][\\/](?:Users|用户)[\\/][^\\/\s\"'<>|;,)）]+[\\/]?", re.I), "<USER_HOME>/"),
    # 其余盘符绝对路径：吃掉直到空白/引号/括号/中文标点
    (re.compile(DRV + r"[A-Za-z]:[\\/][^\s\"'<>|;,()`，。；：、）】]*", re.I), "<LOCAL_PATH>"),
]

LAN_IP = re.compile(
    r"\b(?:192\.168|10\.\d{1,3}|172\.(?:1[6-9]|2\d|3[01]))\.\d{1,3}\.\d{1,3}\b"
)
# 发布前自检用的「绝不该出现」模式
FORBIDDEN = [
    re.compile(r"F:[\\/]Project", re.I),
    re.compile(r"[\\/]f[\\/]Project", re.I),
    re.compile(r"C:[\\/]Users", re.I),
    re.compile(r"霜印繁星喵"),
    re.compile(r"frostnova", re.I),
    re.compile(r"\b(?:192\.168|10\.\d{1,3}|172\.(?:1[6-9]|2\d|3[01]))\.\d{1,3}\.\d{1,3}\b"),
    re.compile(r"3500531428"),
]

REMOTE_OWNER = re.compile(r"^(?P<pre>(?:https?://|ssh://|git@)(?P<host>[^/:]+)[:/])(?P<owner>[^/]+)/(?P<repo>[^/]+)$")


def scrub_text(s: str) -> str:
    """字符串级脱敏（幂等）。"""
    if not s:
        return s
    for pat, rep in ROOT_MAP:
        s = pat.sub(rep, s)
    s = s.replace("<PROJECT_ROOT>//", "<PROJECT_ROOT>/")
    s = LAN_IP.sub("<LAN_HOST>", s)
    for name in PERSONAL:
        s = s.replace(name, "<user>")
    # 用户名占位之后可能留下 <USER_HOME>/<user>/ 之类的重复，收一下
    s = re.sub(r"<USER_HOME>/+<user>/", "<USER_HOME>/", s)
    s = re.sub(r"<PROJECT_ROOT>/+", "<PROJECT_ROOT>/", s)
    s = re.sub(r"<HERMES_HOME>/+", "<HERMES_HOME>/", s)
    s = re.sub(r"<TOOLS_HOME>/+", "<TOOLS_HOME>/", s)
    # 占位符后面的 Windows 反斜杠统一成正斜杠
    s = re.sub(r"(<[A-Z_]+>)\\+", r"\1/", s)
    # 占位符刚好落在串尾时不带尾斜杠（"--root <PROJECT_ROOT>" 才像参数）
    s = re.sub(r"(<[A-Z_]+>)/+$", r"\1", s)
    return s


def mask_remote(remote: str) -> str:
    """git remote：保留 host 与仓库名，owner 抹成 <owner>。本地路径 remote 走 scrub_text。"""
    if not remote:
        return remote
    r = scrub_text(remote.strip())
    if r.startswith("<"):
        return r
    m = REMOTE_OWNER.match(r)
    if m:
        return f"{m.group('pre')}<owner>/{m.group('repo')}"
    return r


def is_forbidden(text: str) -> list[str]:
    hits = []
    for pat in FORBIDDEN:
        m = pat.search(text)
        if m:
            hits.append(m.group(0))
    return hits


# ───────────────────────── 1) 导出脱敏库 ─────────────────────────
# 表间依赖顺序：父表先写，外键才不炸
COPY_ORDER = [
    "project", "tag", "project_alias", "project_tag", "keyword", "module",
    "entry_point", "evidence", "project_relation", "symbol", "note", "ai_job", "scan_run",
]


def bigram_index(text: str) -> str:
    """与 src/textproc.cpp 的 bigram_index 等价：CJK 连续段取相邻二元组，非 CJK 按空白切词。"""
    def is_cjk(cp: int) -> bool:
        return (0x4E00 <= cp <= 0x9FFF) or (0x3400 <= cp <= 0x4DBF) or (0xF900 <= cp <= 0xFAFF)

    out: list[str] = []
    noncjk: list[str] = []
    cjk_run: list[str] = []

    def flush_noncjk() -> None:
        if noncjk:
            out.extend("".join(noncjk).split())
            noncjk.clear()

    def flush_cjk() -> None:
        if not cjk_run:
            return
        if len(cjk_run) == 1:
            out.append(cjk_run[0])
        else:
            for i in range(len(cjk_run) - 1):
                out.append(cjk_run[i] + cjk_run[i + 1])
        cjk_run.clear()

    for ch in text:
        if is_cjk(ord(ch)):
            flush_noncjk()
            cjk_run.append(ch)
        else:
            flush_cjk()
            noncjk.append(ch)
    flush_noncjk()
    flush_cjk()
    return " ".join(out)


def table_columns(con: sqlite3.Connection, table: str) -> list[str]:
    return [r[1] for r in con.execute(f'PRAGMA table_info("{table}")')]


def schema_ddl(src: sqlite3.Connection) -> list[str]:
    """从源库取 DDL：保证导出库与本地库 schema 完全一致（schema/schema.sql 可能落后）。

    FTS 影子表（*_data/_idx/_content/_docsize/_config）由虚拟表自动创建，跳过。
    """
    shadow = re.compile(r"_(data|idx|content|docsize|config)$")
    out: list[str] = []
    for typ, name, sql in src.execute(
            "SELECT type, name, sql FROM sqlite_master "
            "WHERE sql IS NOT NULL AND name NOT LIKE 'sqlite_%' ORDER BY type DESC, name"):
        if shadow.search(name):
            continue
        out.append(sql)
    return out


def export_db(src: Path, out: Path, max_symbols: int) -> int:
    if not src.exists():
        print(f"[ERR] 源库不存在：{src}", file=sys.stderr)
        return 2
    out.parent.mkdir(parents=True, exist_ok=True)
    if out.exists():
        out.unlink()

    s = sqlite3.connect(f"file:{src.as_posix()}?mode=ro", uri=True)
    s.row_factory = sqlite3.Row
    d = sqlite3.connect(out)
    ddl = schema_ddl(s)
    for stmt in ddl:
        d.execute(scrub_text(stmt))   # 注释里也可能带真实路径
    d.execute("PRAGMA foreign_keys = OFF")

    seen_paths: dict[str, int] = {}
    stats: dict[str, tuple[int, int]] = {}   # table -> (读入, 写入)
    drops: dict[str, int] = {}

    for table in COPY_ORDER:
        try:
            cols = table_columns(s, table)
        except sqlite3.DatabaseError:
            continue
        if not cols:
            continue
        rows = s.execute(f'SELECT * FROM "{table}"').fetchall()
        kept = 0
        dropped = 0
        for row in rows:
            vals = []
            for col in cols:
                v = row[col]
                if isinstance(v, str):
                    v = scrub_text(v)
                    if table == "project" and col == "git_remote":
                        v = mask_remote(row["git_remote"])
                    if table == "project" and col == "path":
                        # path 唯一：脱敏后撞车就加 #2/#3 后缀
                        n = seen_paths.get(v, 0) + 1
                        seen_paths[v] = n
                        if n > 1:
                            v = f"{v}#{n}"
                vals.append(v)
            if table == "symbol" and max_symbols and kept >= max_symbols:
                dropped += 1
                continue
            try:
                d.execute(
                    f'INSERT INTO "{table}" ({",".join(cols)}) VALUES ({",".join("?" * len(cols))})',
                    vals,
                )
                kept += 1
            except sqlite3.IntegrityError as e:
                dropped += 1
                if dropped <= 3:
                    print(f"[warn] {table} 跳过一行：{e}", file=sys.stderr)
        stats[table] = (len(rows), kept)
        if dropped:
            drops[table] = dropped
        d.commit()

    # note_fts：bigram 重建（project_fts 由 prodb reindex 负责）
    d.execute("DELETE FROM note_fts")
    for nid, body, tags in d.execute("SELECT id, body, tags FROM note"):
        d.execute(
            "INSERT INTO note_fts(rowid, body, tags) VALUES (?,?,?)",
            (nid, bigram_index(body or ""), bigram_index(tags or "")),
        )
    d.commit()
    d.close()
    s.close()

    print(f"\n[sanitize] {src.name} -> {out}")
    for t, (n_in, n_out) in stats.items():
        extra = f"（丢弃 {drops.get(t, 0)}）" if drops.get(t) else ""
        print(f"  {t:18s} {n_in:7d} -> {n_out:7d}{extra}")
    print(f"  size = {out.stat().st_size / 1048576:.1f} MB")
    return 0


def verify_db(db: Path) -> int:
    """自检：所有文本列 + 原始字节都不许出现敏感词。"""
    con = sqlite3.connect(f"file:{db.as_posix()}?mode=ro", uri=True)
    bad: list[tuple[str, str, str]] = []
    tables = [r[0] for r in con.execute(
        "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE '%fts%'")]
    for t in tables:
        cols = table_columns(con, t)
        for row in con.execute(f'SELECT * FROM "{t}"'):
            for c, v in zip(cols, row):
                if isinstance(v, str):
                    for hit in is_forbidden(v):
                        bad.append((t, c, hit))
    con.close()

    raw = db.read_bytes()
    raw_bad = [p.pattern for p in FORBIDDEN if p.search(raw.decode("utf-8", "ignore"))]

    print(f"\n[verify] 文本列命中 {len(bad)} 处，原始字节命中 {len(raw_bad)} 处")
    for t, c, h in bad[:10]:
        print(f"  ! {t}.{c} 含 {h!r}")
    for p in raw_bad[:10]:
        print(f"  ! 文件字节含 {p!r}")
    return 0 if not bad and not raw_bad else 1


def run_prodb(db: Path, *args: str) -> int:
    if not PRODB_EXE.exists():
        print(f"[warn] 没找到 {PRODB_EXE}，跳过 reindex/doctor（先跑 build.sh）", file=sys.stderr)
        return 0
    env = dict(os.environ, PRODB_DB=str(db))
    for a in args:
        p = subprocess.run([str(PRODB_EXE), a], cwd=str(ROOT), env=env,
                           capture_output=True, text=True, encoding="utf-8", errors="replace")
        print(f"[{a}] rc={p.returncode} {p.stdout.strip()[:400]} {p.stderr.strip()[:200]}")
        if p.returncode != 0:
            return p.returncode
    return 0


# ───────────────────────── 2) 就地脱敏文本 ─────────────────────────
SKIP_DIRS = {".git", "data", "build", "vendor", "dist", "__pycache__", "logs", "node_modules"}


def scrub_tree(target: Path, exts: set[str], apply: bool) -> int:
    changed = 0
    scanned = 0
    files = [target] if target.is_file() else [
        p for p in target.rglob("*")
        if p.is_file() and not (set(p.relative_to(target).parts) & SKIP_DIRS)
    ]
    for p in files:
        if p.suffix.lower() not in exts:
            continue
        try:
            txt = p.read_text(encoding="utf-8")
        except (UnicodeDecodeError, OSError):
            continue
        scanned += 1
        new = scrub_text(txt)
        if new == txt:
            continue
        changed += 1
        rel = p.relative_to(ROOT) if str(p).startswith(str(ROOT)) else p
        n = sum(1 for a, b in zip(txt.splitlines(), new.splitlines()) if a != b)
        print(f"  {'改' if apply else '将改'} {rel}  ({n} 行)")
        if apply:
            p.write_text(new, encoding="utf-8")
    print(f"[scrub] 扫描 {scanned} 个文件，{'已改' if apply else '待改'} {changed} 个")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="prodb 数据脱敏 / 发布前自检")
    ap.add_argument("--src", type=Path, default=DEFAULT_SRC, help="源库（默认 data/prodb.db）")
    ap.add_argument("--out", type=Path, default=ROOT / "dist" / "prodb.public.db", help="导出目标")
    ap.add_argument("--max-symbols", type=int, default=5000, help="符号表上限，0 = 全量")
    ap.add_argument("--scrub", type=Path, help="就地脱敏文本目录（与导出互斥）")
    ap.add_argument("--ext", default="md,json,py,sh,html,yml,yaml,txt", help="--scrub 处理的扩展名")
    ap.add_argument("--apply", action="store_true", help="--scrub 时真正写回（默认只看不改）")
    ap.add_argument("--verify-only", type=Path, help="只对某个库做敏感词自检")
    ap.add_argument("--no-prodb", action="store_true", help="导出后不跑 reindex/doctor")
    a = ap.parse_args()

    if a.verify_only:
        return verify_db(a.verify_only)

    if a.scrub:
        exts = {"." + e.strip().lstrip(".") for e in a.ext.split(",") if e.strip()}
        return scrub_tree(a.scrub.resolve(), exts, a.apply)

    rc = export_db(a.src.resolve(), a.out.resolve(), a.max_symbols)
    if rc:
        return rc
    if not a.no_prodb:
        run_prodb(a.out.resolve(), "reindex", "doctor")
    return verify_db(a.out.resolve())


if __name__ == "__main__":
    sys.exit(main())
