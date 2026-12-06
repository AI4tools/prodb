# -*- coding: utf-8 -*-
"""
backup.py — 资源库快照备份

把 resource-hub 的系统文件（数据库 + 代码 + 配置 + 报表）定期快照到另一个盘。
数据库用 SQLite 官方 backup API 导出，保证 WAL 未落盘时也是一致状态。

用法：
  python backup.py run                 # 立刻做一次快照
  python backup.py run --dry-run       # 只打印计划，不落盘
  python backup.py status              # 看快照列表和最近结果
  python backup.py prune               # 只按保留策略清理
  python backup.py restore <快照名>     # 从快照恢复数据库（恢复前自动留底）
  python backup.py install             # 注册计划任务（默认每 6 小时）
  python backup.py uninstall           # 删除计划任务
  python backup.py daemon [--interval] # 不用计划任务时，前台常驻循环
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import sqlite3
import sys
import time
from datetime import datetime, timedelta

import common as cm

HERE = cm.HERE
CONFIG_PATH = cm.CONFIG_PATH
TASK_NAME = "ResourceHubBackup"

# 公共行为层：配置/路径/格式化统一由 common 提供（对齐 prodb）
load_cfg = cm.load_cfg
now_iso = cm.now_iso
fmt_size = cm.fmt_size
normalize_base = cm.normalize_base

# 快照里附带的代码/配置（均相对项目根；C++ 已取代 res.py，备份脚本保留过渡）
CODE_FILES = ["tools/backup.py", "tools/common.py", "tools/backup.cmd",
              "config.json", "README.md", "schema/resource.sql"]
EXTRA_DIRS = ["reports"]

# --db 命令行参数，由 main 设置
_DB_OVERRIDE = ""


def db_path(cfg: dict) -> str:
    return cm.resolve_db(cfg, _DB_OVERRIDE)


def cfg_backup(cfg) -> dict:
    b = dict(cfg.get("backup") or {})
    b.setdefault("targets", [])
    b.setdefault("interval_hours", 6)
    b.setdefault("keep_recent_days", 3)
    b.setdefault("keep_daily", 30)
    b.setdefault("max_snapshots", 40)
    b.setdefault("min_free_gb", 2)
    b.setdefault("verify_after_run", True)
    return b


def now_tag() -> str:
    return datetime.now().strftime("%Y%m%d-%H%M%S")


def sha256(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def free_bytes(path: str) -> int:
    try:
        return shutil.disk_usage(path).free
    except OSError:
        return 0


# ---------------------------------------------------------------- 快照

def db_snapshot(src_db: str, dst_db: str) -> dict:
    """用 backup API 导出一致性副本，并做 integrity_check。"""
    os.makedirs(os.path.dirname(dst_db), exist_ok=True)
    src = sqlite3.connect(src_db)
    try:
        src.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    except sqlite3.DatabaseError:
        pass
    dst = sqlite3.connect(dst_db)
    try:
        src.backup(dst)
        dst.execute("PRAGMA journal_mode=DELETE")
        ok = dst.execute("PRAGMA integrity_check").fetchone()[0]
    except sqlite3.DatabaseError as e:
        dst.close(); src.close()
        raise SystemExit(f"[FAIL] 源库不可读，快照中止: {e}")
    finally:
        try:
            dst.close()
        except Exception:
            pass
        try:
            src.close()
        except Exception:
            pass
    stats = {}
    con = sqlite3.connect(dst_db)
    try:
        stats["files"] = con.execute(
            "SELECT COUNT(*) FROM files WHERE present=1").fetchone()[0]
        stats["bytes"] = con.execute(
            "SELECT COALESCE(SUM(size),0) FROM files WHERE present=1").fetchone()[0]
        stats["tags"] = con.execute("SELECT COUNT(*) FROM tags").fetchone()[0]
        stats["entries"] = con.execute(
            "SELECT COUNT(*) FROM archive_entries").fetchone()[0]
        stats["roots"] = con.execute("SELECT COUNT(*) FROM roots").fetchone()[0]
    except sqlite3.DatabaseError:
        pass
    finally:
        con.close()
    stats["integrity"] = ok
    return stats


def prev_manifest(target_root: str, exclude=None) -> dict | None:
    """最近一份可用快照的清单；坏快照（manifest 缺失/损坏）跳过。"""
    for s in list_snapshots(target_root):
        if exclude and s["name"] == exclude:
            continue
        if s["meta"].get("db", {}).get("integrity") not in ("ok", None):
            continue
        m = os.path.join(s["path"], "manifest.json")
        if os.path.isfile(m):
            try:
                with open(m, encoding="utf-8") as f:
                    return json.load(f)
            except (OSError, json.JSONDecodeError):
                continue
    return None


def list_snapshots(target_root: str) -> list[dict]:
    d = os.path.join(target_root, "snapshots")
    if not os.path.isdir(d):
        return []
    out = []
    for name in sorted(os.listdir(d)):
        p = os.path.join(d, name)
        if not os.path.isdir(p):
            continue
        if name.endswith(".tmp"):
            continue          # 未完成的快照不参与统计
        mb = os.path.join(p, "manifest.json")
        meta = {}
        if os.path.isfile(mb):
            try:
                with open(mb, encoding="utf-8") as f:
                    meta = json.load(f)
            except (OSError, json.JSONDecodeError):
                meta = {}
        total = sum(os.path.getsize(os.path.join(b, f))
                    for b, _, files in os.walk(p) for f in files)
        out.append({"name": name, "path": p, "bytes": total, "meta": meta})
    return out


def do_snapshot(target_root: str, cfg: dict, dry_run=False) -> dict:
    b = cfg_backup(cfg)
    db = db_path(cfg)
    if not os.path.isfile(db):
        raise SystemExit(f"[FAIL] 数据库不存在: {db}")

    os.makedirs(target_root, exist_ok=True)
    need = os.path.getsize(db) * 2 + (64 << 20)
    if free_bytes(target_root) < max(need, b["min_free_gb"] << 30):
        raise SystemExit(f"[FAIL] 目标盘空间不足: {target_root} "
                         f"剩余 {fmt_size(free_bytes(target_root))}")

    tag = now_tag()
    snap_dir = os.path.join(target_root, "snapshots", tag)
    tmp_dir = snap_dir + ".tmp"
    if os.path.isdir(tmp_dir):
        shutil.rmtree(tmp_dir)
    os.makedirs(tmp_dir, exist_ok=True)
    try:
        return _snapshot_into(target_root, snap_dir, tmp_dir, db, dry_run, tag, b)
    finally:
        if os.path.isdir(tmp_dir):
            shutil.rmtree(tmp_dir, ignore_errors=True)


def _snapshot_into(target_root, snap_dir, tmp_dir, db, dry_run, tag, b) -> dict:
    manifest = {
        "snapshot": tag,
        "created": now_iso(),
        "host": os.environ.get("COMPUTERNAME", ""),
        "source": HERE,
        "db_source": db,
        "kind": "full",
        "files": [],
    }

    # 1. 数据库一致性副本
    db_dst = os.path.join(tmp_dir, "resource.db")
    stats = db_snapshot(db, db_dst)
    manifest["db"] = stats

    # 2. 代码 / 配置 / 报表
    for name in CODE_FILES:
        src = os.path.join(HERE, name)
        if os.path.isfile(src):
            dst = os.path.join(tmp_dir, os.path.basename(name))
            shutil.copy2(src, dst)
    for d in EXTRA_DIRS:
        src = os.path.join(HERE, d)
        if os.path.isdir(src):
            shutil.copytree(src, os.path.join(tmp_dir, d))

    # 3. 清单与校验和
    for root, dirs, files in os.walk(tmp_dir):
        for f in files:
            p = os.path.join(root, f)
            rel = os.path.relpath(p, tmp_dir).replace("\\", "/")
            manifest["files"].append({
                "path": rel, "bytes": os.path.getsize(p), "sha256": sha256(p)})
    manifest["total_bytes"] = sum(x["bytes"] for x in manifest["files"])

    # 4. 与上一份对比，异常骤降要标出来
    prev = prev_manifest(target_root, exclude=tag)
    if prev and prev.get("db", {}).get("files"):
        pf = prev["db"]["files"]
        manifest["prev_snapshot"] = prev.get("snapshot")
        manifest["delta_files"] = stats.get("files", 0) - pf
        if stats.get("files", 0) < pf * 0.8:
            manifest["warning"] = (f"文件数从 {pf} 掉到 {stats.get('files')}，"
                                   "检查是否扫描异常或目录不可访问")
        elif stats.get("files", 0) == pf and stats.get("entries") == prev["db"].get("entries"):
            manifest["unchanged"] = True   # 库没变化时仍留一份，代价只有 22MB

    if dry_run:
        print(f"[dry-run] 将写入 {snap_dir}")
        print(f"[dry-run] 数据库 {fmt_size(os.path.getsize(db))} · "
              f"{stats.get('files')} 个文件 · integrity={stats.get('integrity')}")
        print(f"[dry-run] 快照体积约 {fmt_size(manifest['total_bytes'])}，"
              f"目标剩余 {fmt_size(free_bytes(target_root))}")
        return manifest

    # 写盘前再验一次：坏库不许进快照目录
    good, why = db_ok(db_dst)
    if not good:
        raise SystemExit(f"[FAIL] 生成的库不可用（{why}），快照未提交")

    with open(os.path.join(tmp_dir, "manifest.json"), "w", encoding="utf-8") as f:
        json.dump(manifest, f, ensure_ascii=False, indent=2)
    os.replace(tmp_dir, snap_dir)

    # 5. latest 指针：用硬链接镜像，避免同一份数据在盘上存两遍
    latest = os.path.join(target_root, "latest")
    tmp_latest = latest + ".tmp"
    shutil.rmtree(tmp_latest, ignore_errors=True)
    os.makedirs(tmp_latest, exist_ok=True)
    linked_all = True
    for root, dirs, files in os.walk(snap_dir):
        rel = os.path.relpath(root, snap_dir)
        dst_root = tmp_latest if rel == "." else os.path.join(tmp_latest, rel)
        os.makedirs(dst_root, exist_ok=True)
        for f in files:
            src_p = os.path.join(root, f)
            dst_p = os.path.join(dst_root, f)
            try:
                os.link(src_p, dst_p)
            except (OSError, NotImplementedError, AttributeError):
                shutil.copy2(src_p, dst_p)
                linked_all = False
    shutil.rmtree(latest, ignore_errors=True)
    os.replace(tmp_latest, latest)
    manifest["latest_linked"] = linked_all

    return manifest


def write_status(target_root: str, payload: dict):
    p = os.path.join(target_root, "status.json")
    tmp = p + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(payload, f, ensure_ascii=False, indent=2)
    os.replace(tmp, p)


def log_line(target_root: str, line: str):
    try:
        os.makedirs(os.path.join(target_root, "logs"), exist_ok=True)
    except OSError:
        return   # 目标盘不可用时不要掩盖真正的错误
    p = os.path.join(target_root, "logs",
                     "backup-%s.log" % datetime.now().strftime("%Y%m"))
    try:
        with open(p, "a", encoding="utf-8") as f:
            f.write(f"{now_iso()}  {line}\n")
    except OSError:
        pass


def physical_disk_map() -> dict[str, int]:
    """盘符 → 物理磁盘编号。用来确认备份真的落在另一块盘上。"""
    import subprocess
    ps = (
        "$ErrorActionPreference='SilentlyContinue';"
        "$map=@{};"
        "Get-CimInstance Win32_DiskDrive | ForEach-Object {"
        "  $d=$_;"
        "  $parts=Get-CimAssociatedInstance -InputObject $d -ResultClassName Win32_DiskPartition;"
        "  foreach ($p in $parts) {"
        "    $dr=Get-CimAssociatedInstance -InputObject $p -ResultClassName Win32_LogicalDisk;"
        "    if ($dr) { $map[$dr.DeviceID]=$d.Index } } };"
        "$map | ConvertTo-Json -Compress"
    )
    try:
        r = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass",
                            "-Command", ps], capture_output=True, text=True,
                           encoding="utf-8", errors="replace", timeout=60)
        if r.returncode == 0 and r.stdout.strip():
            data = json.loads(r.stdout.strip())
            return {k: int(v) for k, v in data.items()}
    except Exception:
        pass
    return {}


def cmd_doctor(cfg, args):
    """体检：快照是否可用、是否有异地、任务是否在跑。"""
    b = cfg_backup(cfg)
    db = db_path(cfg)
    problems, notes = [], []

    print("== 本地")
    if os.path.isfile(db):
        good, why = db_ok(db)
        print(f"   数据库 {fmt_size(os.path.getsize(db))}  {why}")
        if not good:
            problems.append(f"本地数据库不可用：{why}")
    else:
        problems.append(f"数据库不存在：{db}")

    dm = physical_disk_map()
    src_drive = os.path.splitdrive(db)[0].upper()
    print(f"   所在盘 {src_drive}（物理磁盘 {dm.get(src_drive, '?')}）")

    for t in b["targets"]:
        t = os.path.abspath(t)
        print(f"\n== 备份目标 {t}")
        ready, why = target_ready(t)
        print(f"   可写 {ready}  {why}")
        if not ready:
            problems.append(f"{t}: {why}")
            continue
        fd = os.path.splitdrive(t)[0].upper()
        same_disk = dm.get(fd) == dm.get(src_drive) and dm
        print(f"   所在盘 {fd}（物理磁盘 {dm.get(fd, '?')}）"
              f"  {'⚠ 与源同盘' if same_disk else '异地 ✓'}")
        if same_disk:
            problems.append(f"{t} 与数据库在**同一块物理盘**上，盘坏了数据全丢")
        print(f"   剩余空间 {fmt_size(free_bytes(t))}")

        snaps = list_snapshots(t)
        corrupt = set()
        cp = os.path.join(t, "corrupt.json")
        if os.path.isfile(cp):
            try:
                corrupt = set(json.load(open(cp, encoding="utf-8")))
            except (OSError, json.JSONDecodeError):
                pass
        good_snaps = [s for s in snaps if s["name"] not in corrupt
                      and s["meta"].get("db", {}).get("integrity") == "ok"]
        print(f"   快照 {len(snaps)} 份，可用 {len(good_snaps)} 份"
              + (f"，损坏标记 {len(corrupt)} 份" if corrupt else ""))
        if not good_snaps:
            problems.append(f"{t} 没有任何可用快照")
            continue

        newest = good_snaps[-1]
        try:
            ts = datetime.strptime(newest["name"], "%Y%m%d-%H%M%S")
            age_h = (datetime.now() - ts).total_seconds() / 3600
            state = "正常" if age_h <= b["interval_hours"] * 2.5 else "太旧了"
            print(f"   最新可用 {newest['name']}（{age_h:.1f} 小时前）{state}")
            if age_h > b["interval_hours"] * 2.5:
                problems.append(f"{t} 最新快照已 {age_h:.1f} 小时未更新")
        except ValueError:
            pass
        print(f"   快照里的库 {newest['meta'].get('db', {}).get('files')} 个文件 / "
              f"{fmt_size(newest['meta'].get('db', {}).get('bytes'))}")

        # 与本地对比：早于本地修改时间就该重跑了
        st = os.path.join(t, "status.json")
        if os.path.isfile(st):
            try:
                s = json.load(open(st, encoding="utf-8"))
                if not s.get("ok"):
                    problems.append(f"{t} 上次备份标记为失败")
                if s.get("warning"):
                    problems.append(f"{t} {s['warning']}")
            except (OSError, json.JSONDecodeError):
                pass

    print("\n== 计划任务")
    info = task_info()
    if info:
        print(f"   每 {b['interval_hours']} 小时，上次 {info.get('last', '?')}，"
              f"结果 {info.get('result', '?')}")
        if "成功" not in str(info.get("result", "")) and info.get("result") not in ("0",):
            problems.append(f"计划任务上次结果异常: {info.get('result')}")
    else:
        problems.append("计划任务未注册，只能手动跑")
        print("   未注册")

    print("\n== 结论")
    if problems:
        for p in problems:
            print("   ✗ " + p)
        print("\n   修: 手工 `python backup.py run`，任务没注册就 `python backup.py install`")
        return 1
    print("   ✓ 全部检查通过")
    return 0


def ensure_index_fresh(cfg: dict, max_age_hours: float = 24) -> str | None:
    """索引太旧就先跑一次增量扫描，让备份的库是当前的。"""
    db = db_path(cfg)
    if not os.path.isfile(db):
        return None
    try:
        con = sqlite3.connect("file:%s?mode=ro" % db.replace("\\", "/"), uri=True)
        row = con.execute("SELECT finished FROM scans ORDER BY id DESC LIMIT 1").fetchone()
        con.close()
    except sqlite3.DatabaseError:
        return None
    if not row or not row[0]:
        return None
    try:
        last = datetime.fromisoformat(row[0])
    except ValueError:
        return None
    age = (datetime.now() - last).total_seconds() / 3600
    if age < max_age_hours:
        return None

    import subprocess
    exe = os.path.join(HERE, "build", "prodb.exe")
    if not os.path.isfile(exe):
        return "索引已过期，但找不到 build/prodb.exe，无法刷新"
    r = subprocess.run([exe, "res", "scan"], cwd=HERE, capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if r.returncode != 0:
        return f"扫描失败: {(r.stderr or '').strip()[:200]}"
    tail = [l for l in (r.stdout or "").splitlines() if l.startswith("[scan]")]
    return f"索引已过期 {age:.1f}h，已先刷新: " + (tail[0] if tail else "ok")


def target_ready(path: str) -> tuple[bool, str]:
    """目标盘/目录是否可用：盘符不存在、权限不足、只读都要能明确报出来。"""
    drive = os.path.splitdrive(path)[0]
    if drive and not os.path.isdir(drive + os.sep):
        return False, f"盘符不可用: {drive}"
    parent = os.path.dirname(path.rstrip("\\/")) or drive + os.sep
    probe = parent
    while probe and not os.path.isdir(probe):
        up = os.path.dirname(probe.rstrip("\\/"))
        if up == probe:
            break
        probe = up
    if not os.path.isdir(probe):
        return False, f"上级目录不存在: {probe}"
    if not os.access(probe, os.W_OK):
        return False, f"不可写: {probe}"
    return True, ""


def prune(target_root: str, cfg: dict, keep_override=None) -> list[str]:
    b = cfg_backup(cfg)
    snaps = list_snapshots(target_root)
    if not snaps:
        return []
    keep_recent = timedelta(days=b["keep_recent_days"])
    cutoff = datetime.now() - keep_recent

    keep = {snaps[-1]["name"]}
    for s in snaps:
        try:
            ts = datetime.strptime(s["name"], "%Y%m%d-%H%M%S")
        except ValueError:
            keep.add(s["name"])
            continue
        if ts >= cutoff:
            keep.add(s["name"])

    # 每天保留最新一份
    by_day = {}
    for s in snaps:
        day = s["name"][:8]
        by_day.setdefault(day, []).append(s)
    daily_kept = 0
    for day in sorted(by_day, reverse=True):
        if daily_kept >= b["keep_daily"]:
            break
        keep.add(by_day[day][-1]["name"])
        daily_kept += 1

    allowed = max(keep_override or b["max_snapshots"], 1)
    removed = []
    ordered = sorted(snaps, key=lambda s: s["name"], reverse=True)
    kept_count = 0
    for s in ordered:
        if s["name"] in keep and kept_count < allowed:
            kept_count += 1
            continue
        shutil.rmtree(s["path"], ignore_errors=True)
        removed.append(s["name"])
    return removed


def verify_snapshot(target: str, snap_name: str, quick=False) -> list[tuple[str, str]]:
    snaps = list_snapshots(target)
    s = next((x for x in snaps if x["name"] == snap_name), None)
    if not s:
        return [(snap_name, "快照不存在")]
    bad = []
    checked = 0
    for item in s["meta"].get("files", []):
        p = os.path.join(s["path"], item["path"].replace("/", os.sep))
        if not os.path.isfile(p):
            bad.append((item["path"], "缺失")); continue
        if os.path.getsize(p) != item["bytes"]:
            bad.append((item["path"], "大小不符")); continue
        if not quick and sha256(p) != item["sha256"]:
            bad.append((item["path"], "哈希不符"))
        checked += 1
    if s["meta"].get("db", {}).get("integrity") != "ok":
        bad.append(("resource.db", "integrity_check 未通过"))
    return bad


def cmd_verify(cfg, args):
    """逐份核对快照里每个文件的 sha256，检测静默损坏。"""
    b = cfg_backup(cfg)
    target = os.path.abspath(args.target or (b["targets"][0] if b["targets"] else ""))
    snaps = list_snapshots(target)
    if args.snapshot:
        snaps = [s for s in snaps if s["name"] == args.snapshot]
    if not snaps:
        print("[FAIL] 没有可校验的快照")
        return 2
    rc = 0
    for s in snaps:
        m = s["meta"]
        bad = []
        checked = 0
        for item in m.get("files", []):
            p = os.path.join(s["path"], item["path"].replace("/", os.sep))
            if not os.path.isfile(p):
                bad.append((item["path"], "缺失"))
                continue
            if os.path.getsize(p) != item["bytes"]:
                bad.append((item["path"], "大小不符"))
                continue
            if not args.quick and sha256(p) != item["sha256"]:
                bad.append((item["path"], "哈希不符"))
            checked += 1
        db = m.get("db", {})
        ic = db.get("integrity")
        if not m.get("files"):
            bad.append(("manifest.json", "清单缺失，无法校验"))
        print(f"{s['name']}  {checked}/{len(m.get('files', []))} 文件已校验  "
              f"db integrity={ic}  "
              f"{'OK' if not bad and ic == 'ok' else str(len(bad) or 1) + ' 处异常'}")
        for path, why in bad[:10]:
            print(f"   ! {why}: {path}")
        if bad or ic != "ok":
            rc = 1
    return rc


def cmd_run(cfg, args):
    b = cfg_backup(cfg)
    targets = [args.target] if args.target else b["targets"]
    if not targets:
        print("[FAIL] config.json 里没有 backup.targets")
        print("       示例: \"backup\": {\"targets\": [\"E:\\\\Backups\\\\resource-hub\"]}")
        return 2
    rc = 0
    for t in targets:
        t = os.path.abspath(t)
        ready, why = target_ready(t)
        if not ready:
            print(f"[FAIL] {t}: {why}")
            log_line(t, f"FAIL {why}")
            rc = 2
            continue
        try:
            if os.path.dirname(t) and not os.path.isdir(os.path.dirname(t)):
                os.makedirs(os.path.dirname(t), exist_ok=True)
            m = do_snapshot(t, cfg, dry_run=args.dry_run)
            if args.dry_run:
                continue
            removed = [] if args.no_prune else prune(t, cfg, args.keep)
            verify_msg = ""
            if b.get("verify_after_run") and not args.no_verify:
                bad = verify_snapshot(t, m["snapshot"])
                verify_msg = "ok" if not bad else f"{len(bad)} 处异常"
                if bad:
                    rc = 2
            status = {
                "last_run": now_iso(),
                "target": t,
                "snapshot": m["snapshot"],
                "db_files": m.get("db", {}).get("files"),
                "db_bytes": m.get("db", {}).get("bytes"),
                "size": m["total_bytes"],
                "integrity": m.get("db", {}).get("integrity"),
                "verify": verify_msg or None,
                "warning": m.get("warning"),
                "pruned": removed,
                "ok": not bad if verify_msg else True,
            }
            if m.get("warning"):
                rc = 1
            write_status(t, status)
            log_line(t, f"OK snapshot={m['snapshot']} size={fmt_size(m['total_bytes'])} "
                        f"db_files={status['db_files']} pruned={len(removed)}"
                        + (f" verify={verify_msg}" if verify_msg else "")
                        + (f" WARN={m['warning']}" if m.get("warning") else ""))
            print(f"[OK] {t}")
            print(f"     快照 {m['snapshot']} · {fmt_size(m['total_bytes'])} · "
                  f"{status['db_files']} 个文件 · integrity={status['integrity']}"
                  + (f" · 校验={verify_msg}" if verify_msg else ""))
            if m.get("warning"):
                print(f"[WARN] {m['warning']}")
            if removed:
                print(f"     按保留策略清理 {len(removed)} 份旧快照")
        except SystemExit as e:
            print(str(e)); log_line(t, f"FAIL {e}"); rc = 2
        except Exception as e:
            print(f"[FAIL] {t}: {type(e).__name__}: {e}")
            log_line(t, f"FAIL {type(e).__name__}: {e}")
            rc = 2
    return rc


def cmd_status(cfg, args):
    b = cfg_backup(cfg)
    for t in ([args.target] if args.target else b["targets"]):
        t = os.path.abspath(t)
        print(f"== {t}")
        if not os.path.isdir(t):
            print("   目标盘/目录不可访问")
            continue
        st = os.path.join(t, "status.json")
        if os.path.isfile(st):
            with open(st, encoding="utf-8") as f:
                s = json.load(f)
            print(f"   最近一次 {s.get('last_run')}  快照 {s.get('snapshot')}  "
                  f"{fmt_size(s.get('size'))}  integrity={s.get('integrity')}")
            if s.get("warning"):
                print(f"   [WARN] {s['warning']}")
        snaps = list_snapshots(t)
        corrupt = set()
        cp = os.path.join(t, "corrupt.json")
        if os.path.isfile(cp):
            try:
                corrupt = set(json.load(open(cp, encoding="utf-8")))
            except (OSError, json.JSONDecodeError):
                corrupt = set()
        if corrupt:
            print(f"   [!] 被标记为损坏的快照: {', '.join(sorted(corrupt))}")
            print("       可删除它们: 手工 remove 目录，或清空 corrupt.json")
        if not snaps:
            print("   还没有快照")
            continue
        used = sum(s["bytes"] for s in snaps)
        print(f"   共 {len(snaps)} 份快照 / {fmt_size(used)}  "
              f"（{snaps[0]['name'][:8]} → {snaps[-1]['name'][:8]}）")
        for s in snaps[-5:]:
            db = s["meta"].get("db", {})
            flag = " ✗损坏" if s["name"] in corrupt else ""
            print(f"     {s['name']}  {fmt_size(s['bytes']):>9}  "
                  f"{db.get('files', '?')} 个文件  integrity={db.get('integrity')}{flag}")
        # 最新一份是否是「可用」的那份
        good = [s for s in snaps if s["name"] not in corrupt
                and s["meta"].get("db", {}).get("integrity") == "ok"]
        if not good:
            print("   [!] 没有任何一份通过的快照，建议立刻 python backup.py run")
        free = free_bytes(t)
        print(f"   剩余空间 {fmt_size(free)}")
    print()
    print("== 计划任务")
    info = task_info()
    if info:
        print(f"   状态 {info.get('state', '?')}   下次 {info.get('next', '?')}   "
              f"上次 {info.get('last', '?')}")
        print(f"   频率 {info.get('interval', '?')}   "
              f"上次结果 {info.get('result', '(无记录)')}")
    else:
        print("   未注册（python backup.py install 可创建）")


def schtasks_decode(raw: bytes) -> str:
    """schtasks 的输出跟随控制台代码页，中文系统是 GBK；按需回退。"""
    for enc in ("gbk", "utf-8", "utf-16"):
        try:
            txt = raw.decode(enc)
        except (UnicodeDecodeError, LookupError):
            continue
        if "\ufffd" not in txt:
            return txt
    return raw.decode("gbk", errors="replace")


def task_info() -> dict | None:
    import subprocess
    try:
        r = subprocess.run(["schtasks", "/Query", "/TN", TASK_NAME, "/XML"],
                           capture_output=True)
    except Exception:
        return None
    if r.returncode != 0:
        return None
    raw = schtasks_decode(r.stdout)
    d = {}
    if "<Interval>" in raw:
        iv = raw.split("<Interval>")[1].split("</Interval>")[0]
        iv = iv.replace("PT", "").replace("H", "")
        d["interval"] = f"每 {iv} 小时"
    if "<StartBoundary>" in raw:
        d["start"] = raw.split("<StartBoundary>")[1].split("</StartBoundary>")[0]

    r2 = subprocess.run(["schtasks", "/Query", "/TN", TASK_NAME, "/FO", "LIST", "/V"],
                        capture_output=True)
    if r2.returncode == 0:
        txt = schtasks_decode(r2.stdout)
        keys = {
            "下次运行时间": "next", "Next Run Time": "next",
            "上次运行时间": "last", "Last Run Time": "last",
            "上次结果": "result", "Last Result": "result",
            "模式": "state", "Status": "state",
        }
        for line in txt.splitlines():
            if ":" not in line:
                continue
            k, _, v = line.partition(":")
            k, v = k.strip(), v.strip()
            if k in keys:
                d[keys[k]] = v
        if d.get("result") == "0":
            d["result"] = "0（成功）"
    return d or None


def cmd_prune(cfg, args):
    b = cfg_backup(cfg)
    for t in ([args.target] if args.target else b["targets"]):
        removed = prune(os.path.abspath(t), cfg, args.keep)
        print(f"{t}: 清理 {len(removed)} 份")
        for r in removed:
            print("   -", r)


def db_ok(path: str) -> tuple[bool, str]:
    """先验证再覆盖：坏库绝不能落到正式位置。"""
    if not os.path.isfile(path):
        return False, "文件不存在"
    try:
        con = sqlite3.connect("file:%s?mode=ro" % path.replace("\\", "/"), uri=True)
    except sqlite3.DatabaseError as e:
        return False, f"打不开: {e}"
    try:
        r = con.execute("PRAGMA integrity_check").fetchone()
        ic = r[0] if r else "?"
        n = con.execute("SELECT COUNT(*) FROM files WHERE present=1").fetchone()[0]
        return (ic == "ok" and n > 0), f"integrity={ic}, {n} 个文件"
    except sqlite3.DatabaseError as e:
        return False, f"查询失败: {e}"
    finally:
        con.close()


def find_restorable(target: str, prefer: str | None = None) -> tuple[str | None, str]:
    """从新到旧找第一份真正可用的快照（既看清单，也实际打开库验一遍）。"""
    corrupt = set()
    cp = os.path.join(target, "corrupt.json")
    if os.path.isfile(cp):
        try:
            corrupt = set(json.load(open(cp, encoding="utf-8")))
        except (OSError, json.JSONDecodeError):
            corrupt = set()

    snaps = list_snapshots(target)
    if prefer:
        snaps = [s for s in snaps if s["name"] == prefer]
    for s in reversed(snaps):
        if s["name"] in corrupt:
            continue
        if s["meta"].get("db", {}).get("integrity") != "ok":
            continue
        if not s["meta"].get("files"):
            continue
        good, why = db_ok(os.path.join(s["path"], "resource.db"))
        if not good:
            mark_corrupt(target, s["name"])
            continue
        return s["name"], why
    return None, "没有可通过校验的快照"


def mark_corrupt(target: str, snap_name: str):
    p = os.path.join(target, "corrupt.json")
    try:
        marks = json.load(open(p, encoding="utf-8")) if os.path.isfile(p) else []
    except (OSError, json.JSONDecodeError):
        marks = []
    if snap_name not in marks:
        marks.append(snap_name)
        with open(p, "w", encoding="utf-8") as f:
            json.dump(marks, f, ensure_ascii=False, indent=2)


def newest_good_snapshot(target: str) -> tuple[str | None, str]:
    return find_restorable(target)


def cmd_restore(cfg, args):
    b = cfg_backup(cfg)
    target = os.path.abspath(args.target or (b["targets"][0] if b["targets"] else ""))
    snap_name = args.snapshot
    auto = snap_name in ("latest", "newest", "auto")
    if auto:
        snap_name, why0 = find_restorable(target)
        if not snap_name:
            print(f"[FAIL] {why0}")
            return 2
        print(f"选中最新可用快照: {snap_name}")
    snap = os.path.join(target, "snapshots", snap_name)
    if not os.path.isdir(snap):
        print(f"[FAIL] 快照不存在: {snap}")
        return 2
    src_db = os.path.join(snap, "resource.db")
    if not os.path.isfile(src_db):
        print("[FAIL] 快照里没有 resource.db")
        return 2
    db = db_path(cfg)

    # 关键：先把候选库验完，再动正式库
    good, why = db_ok(src_db)
    if not good:
        mark_corrupt(target, snap_name)
        print(f"[FAIL] 快照 {snap_name} 里的库不可用（{why}），已标记损坏")
        if auto:
            print("       继续尝试更早的快照…")
            nxt, why2 = find_restorable(target)
            if not nxt:
                print(f"[FAIL] {why2}，正式库未被改动")
                return 2
            print(f"       改用: {nxt}（{why2}）")
            snap_name = nxt
            snap = os.path.join(target, "snapshots", snap_name)
            src_db = os.path.join(snap, "resource.db")
            good, why = db_ok(src_db)
            if not good:
                print(f"[FAIL] 备用快照也不可用: {why}，正式库未被改动")
                return 2
        else:
            print("       正式库未被改动")
            return 2
    print(f"快照可用：{why}")

    # 现有库留底（连 WAL 一起，避免留个半截）
    safe = None
    if os.path.isfile(db):
        safe = db + ".before-restore-" + now_tag()
        try:
            src = sqlite3.connect(db)
            dst = sqlite3.connect(safe)
            src.backup(dst)
            dst.close(); src.close()
            print("恢复前已留底:", os.path.basename(safe))
        except sqlite3.DatabaseError:
            shutil.copy2(db, safe)
            safe = safe
            print("恢复前已留底(直接拷贝):", os.path.basename(safe))

    for suffix in ("-wal", "-shm"):
        f = db + suffix
        if os.path.exists(f):
            os.remove(f)
    shutil.copy2(src_db, db)

    good, why = db_ok(db)
    if not good:
        print(f"[FAIL] 恢复后校验失败：{why}")
        if safe and os.path.isfile(safe):
            shutil.copy2(safe, db)
            print("       已自动回滚到恢复前的库")
        return 2
    print(f"[OK] 已恢复 {snap_name} → {db}  {why}")
    print("     提示: 恢复后跑一次 `build/prodb.exe res scan` 让索引与磁盘重新对齐")

    # 恢复前留底不要无限堆积，只留最近 3 份
    dbdir = os.path.dirname(db)
    safes = sorted(f for f in os.listdir(dbdir) if ".before-restore-" in f)
    for old in safes[:-3]:
        try:
            os.remove(os.path.join(dbdir, old))
        except OSError:
            pass
    return 0


TASK_XML = """<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.2" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo>
    <Description>资源库定期备份到其他盘</Description>
  </RegistrationInfo>
  <Triggers>
    <TimeTrigger>
      <StartBoundary>{start}</StartBoundary>
      <Repetition>
        <Interval>PT{hours}H</Interval>
        <StopAtDurationEnd>false</StopAtDurationEnd>
      </Repetition>
      <Enabled>true</Enabled>
    </TimeTrigger>
  </Triggers>
  <Principals>
    <Principal id="Author">
      <LogonType>InteractiveToken</LogonType>
      <RunLevel>LeastPrivilege</RunLevel>
    </Principal>
  </Principals>
  <Settings>
    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>
    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>
    <StartWhenAvailable>true</StartWhenAvailable>
    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>
    <IdleSettings>
      <StopOnIdleEnd>false</StopOnIdleEnd>
      <RestartOnIdle>false</RestartOnIdle>
    </IdleSettings>
    <ExecutionTimeLimit>PT1H</ExecutionTimeLimit>
    <Enabled>true</Enabled>
  </Settings>
  <Actions Context="Author">
    <Exec>
      <Command>{python}</Command>
      <Arguments>"{script}" run</Arguments>
      <WorkingDirectory>{workdir}</WorkingDirectory>
    </Exec>
  </Actions>
</Task>
"""


def xml_escape(s: str) -> str:
    return (s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;"))


def cmd_install(cfg, args):
    import subprocess
    b = cfg_backup(cfg)
    interval = int(args.interval or b["interval_hours"])
    python = sys.executable
    script = os.path.join(HERE, "tools", "backup.py")

    xml = TASK_XML.format(
        start=datetime.now().strftime("%Y-%m-%dT%H:%M:%S"),
        hours=interval,
        python=xml_escape(python),
        script=xml_escape(script),
        workdir=xml_escape(HERE),
    )
    tmp_xml = os.path.join(os.environ.get("TEMP", HERE), f"{TASK_NAME}.xml")
    with open(tmp_xml, "w", encoding="utf-16") as f:
        f.write(xml)

    r = subprocess.run(["schtasks", "/Create", "/TN", TASK_NAME, "/XML", tmp_xml, "/F"],
                       capture_output=True, text=True, encoding="utf-8", errors="replace")
    try:
        os.remove(tmp_xml)
    except OSError:
        pass

    if r.returncode != 0:
        print("[FAIL] 注册计划任务失败:", (r.stderr or r.stdout or "").strip()[:500])
        print("       备选：python backup.py daemon  （前台常驻）")
        print("       或在“任务计划程序”里手动新建，执行:")
        print(f'         "{python}" "{script}" run')
        return 2

    print(f"[OK] 已注册 {TASK_NAME}")
    print(f"     频率: 每 {interval} 小时（错过的会在下次有机会时补跑）")
    print(f"     执行: \"{python}\" \"{script}\" run")
    print(f"     立刻验证: schtasks /Run /TN {TASK_NAME}")
    print("     查看结果: python backup.py status")
    return 0


def cmd_uninstall(cfg, args):
    import subprocess
    r = subprocess.run(["schtasks", "/Delete", "/TN", TASK_NAME, "/F"],
                       capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    if r.returncode == 0:
        print(f"[OK] 已删除计划任务 {TASK_NAME}")
    else:
        print("删除失败:", (r.stderr or r.stdout or "").strip()[:300])
    return 0 if r.returncode == 0 else 2


def cmd_daemon(cfg, args):
    b = cfg_backup(cfg)
    interval = args.interval or b["interval_hours"]
    print(f"[daemon] 每 {interval} 小时备份一次，Ctrl+C 退出")
    while True:
        # 先等一个间隔，避免启动瞬间和计划任务撞车
        try:
            time.sleep(max(60, interval * 3600))
        except KeyboardInterrupt:
            print("\n[daemon] 退出")
            return 0
        try:
            cmd_run(cfg, argparse.Namespace(target=None, dry_run=False,
                                            no_prune=False, keep=None))
        except KeyboardInterrupt:
            print("\n[daemon] 退出")
            return 0
        except Exception as e:
            print("[daemon]", type(e).__name__, e)


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8")
    except Exception:
        pass
    ap = argparse.ArgumentParser(prog="backup.py", description="资源库快照备份")
    ap.add_argument("--db", help="数据库路径（覆盖 RESOURCE_DB 与 config.db）")
    sub = ap.add_subparsers(dest="cmd", required=True)

    r = sub.add_parser("run", help="立刻做一次快照")
    r.add_argument("--target"); r.add_argument("--dry-run", action="store_true")
    r.add_argument("--no-prune", action="store_true"); r.add_argument("--keep", type=int)
    r.add_argument("--no-verify", action="store_true")
    r.add_argument("--max-scan-age-hours", type=float, default=24,
                   help="索引超过这么久就先增量扫描，0 表示总是扫")

    s = sub.add_parser("status", help="快照列表与最近结果")
    s.add_argument("--target")

    p = sub.add_parser("prune", help="按保留策略清理")
    p.add_argument("--target"); p.add_argument("--keep", type=int)

    rs = sub.add_parser("restore", help="从快照恢复数据库")
    rs.add_argument("snapshot", help="快照名，或 latest 表示最新可用的一份")
    rs.add_argument("--target")

    v = sub.add_parser("verify", help="校验快照完整性（sha256）")
    v.add_argument("snapshot", nargs="?")
    v.add_argument("--target"); v.add_argument("--quick", action="store_true",
                                               help="只比对大小，不算哈希")

    i = sub.add_parser("install", help="注册计划任务")
    i.add_argument("--interval", type=int, help="小时，默认取 config")

    sub.add_parser("uninstall", help="删除计划任务")

    sub.add_parser("doctor", help="体检：快照可用性 / 异地 / 任务状态")

    d = sub.add_parser("daemon", help="前台常驻循环")
    d.add_argument("--interval", type=int)

    args = ap.parse_args()
    global _DB_OVERRIDE
    _DB_OVERRIDE = args.db or ""
    cfg = load_cfg()

    # 定时任务只在备份系统文件；顺手确认索引没过期，过期就先增量扫一遍
    if args.cmd == "run" and not args.dry_run:
        try:
            fresh = ensure_index_fresh(cfg, getattr(args, "max_scan_age_hours", 24))
            if fresh:
                print(f"[scan] {fresh}")
        except Exception as e:
            print(f"[warn] 自动扫描跳过: {type(e).__name__}: {e}")

    fn = globals()["cmd_" + args.cmd]
    rc = fn(cfg, args)
    raise SystemExit(rc or 0)


if __name__ == "__main__":
    main()
