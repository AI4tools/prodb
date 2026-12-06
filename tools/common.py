# -*- coding: utf-8 -*-
"""
common.py — resource-hub 公共行为层（对齐 prodb/common.hpp 的角色）

集中四件事，供 res.py / backup.py 共用：
  1. 配置加载：环境变量 > config.json（对齐 prodb 的 PRODB_DB / PRODB_JSON）
  2. 数据库路径：--db > RESOURCE_DB > config.db > 脚本相对默认路径
  3. JSON 输出：emit() 成功 {"ok":true,...}，die() 失败 {"ok":false,"error":...} 走 stderr
  4. 日志与格式化：log() 走 stderr，now_iso() / fmt_size()

约定与 prodb 一致：
  - 环境变量前缀 RESOURCE_（prodb 是 PRODB_）
  - 所有路径默认相对脚本所在目录，不用绝对路径硬编码
  - stdout 只放数据，日志走 stderr
"""
from __future__ import annotations

import json
import os
import sys
from datetime import datetime

# 合并后 tools/ 是项目根的子目录；配置与数据库锚定到项目根
HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CONFIG_PATH = os.path.join(HERE, "config.json")
DEFAULT_DB = "data/resource.db"

# 全局 JSON 模式，由 CLI 的 --json / RESOURCE_JSON 设置
_JSON = False


def set_json(on: bool) -> None:
    global _JSON
    _JSON = bool(on)


def json_enabled() -> bool:
    return _JSON


def json_default() -> bool:
    """对齐 prodb 的 PRODB_JSON=1：环境变量可默认打开 JSON 输出。"""
    return os.environ.get("RESOURCE_JSON") == "1"


def load_cfg() -> dict:
    """读 config.json；路径全部相对本文件，不用硬编码 home。"""
    with open(CONFIG_PATH, encoding="utf-8") as f:
        return json.load(f)


def resolve_db(cfg: dict, override: str = "") -> str:
    """统一数据库路径解析（res.py / backup.py 都走这里）。

    优先级：--db 参数 > RESOURCE_DB 环境变量 > config.db > 默认 db/resource.db
    相对路径一律锚定脚本目录，保证整体目录可搬走。
    """
    p = override or os.environ.get("RESOURCE_DB") or cfg.get("db") or DEFAULT_DB
    return p if os.path.isabs(p) else os.path.join(HERE, p)


def normalize_base(p: str) -> str:
    """把相对路径锚定脚本目录；绝对路径原样返回。"""
    return p if os.path.isabs(p) else os.path.join(HERE, p)


def now_iso() -> str:
    return datetime.now().isoformat(timespec="seconds")


def fmt_size(n) -> str:
    n = float(n or 0)
    for u in ("B", "KB", "MB", "GB", "TB"):
        if n < 1024 or u == "TB":
            return f"{n:.0f}{u}" if u == "B" else f"{n:.1f}{u}"
        n /= 1024
    return f"{n:.1f}TB"


def log(msg: str) -> None:
    """日志走 stderr，不污染 stdout 的数据/协议帧。"""
    print(msg, file=sys.stderr, flush=True)


def emit(obj) -> None:
    """成功输出：仅 JSON 模式打印，人类模式由各命令自行 print 表格。"""
    if _JSON:
        print(json.dumps(obj, ensure_ascii=False))
        sys.stdout.flush()


def ok(**fields) -> None:
    emit({"ok": True, **fields})


def die(msg: str, code: int = 1) -> None:
    """失败输出：对齐 prodb 的 die()，JSON 格式写 stderr 后退出。"""
    print(json.dumps({"ok": False, "error": msg}, ensure_ascii=False), file=sys.stderr)
    sys.stdout.flush()
    raise SystemExit(code)


def emit_error(msg: str) -> None:
    """非致命错误：JSON 模式写 stderr（对齐 prodb），人类模式写 stderr。"""
    print(json.dumps({"ok": False, "error": msg}, ensure_ascii=False), file=sys.stderr)
