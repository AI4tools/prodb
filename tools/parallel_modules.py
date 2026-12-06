#!/usr/bin/env python3
"""并行派工：用 Trae 的「新建任务」开多个并发会话，每个会话派一个项目。

流程：每批 N 个项目 → 各自 newtask + 发送 → 等本批 JSON 全部落地 → 下一批。
用法：
  python tools/parallel_modules.py --concurrency 6
  python tools/parallel_modules.py --concurrency 6 --only FPSGame
  python tools/parallel_modules.py --resume      # 跳过已有模块的项目
"""
import json
import os
import re
import sqlite3
import subprocess
import sys
import time

sys.stdout.reconfigure(encoding='utf-8', errors='replace')

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PRODB = os.path.join(ROOT, 'build', 'prodb.exe').replace('\\', '/')
DB = os.environ.get('PRODB_DB', os.path.join(ROOT, 'data', 'prodb.db')).replace('\\', '/')
ENV = dict(os.environ, PRODB_DB=DB)
OUTDIR = os.path.join(ROOT, 'docs', 'modules')
os.makedirs(OUTDIR, exist_ok=True)

import importlib.util
_spec = importlib.util.spec_from_file_location('trae_drive', os.path.join(ROOT, 'tools', 'trae_drive.py'))
td = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(td)

PROMPT = '''项目根目录：{path}

你自己去浏览这个目录，找出其中成体系的子系统/模块。判断必须基于你实际读到的代码和目录结构，不要只凭目录名猜。

把结果写进文件：{target}
格式（严格）：
{{"project":"{name}","modules":[{{"rel":"相对项目根的路径","summary":"一句话中文说明，30字内","role":"src|test|tool|editor|docs","loc":代码行数}}]}}

要求：
- 只收录真正成体系的模块（多文件、职责明确），跳过 Packages/Plugins/第三方/示例
- 每个 rel 必须是真实存在的目录
- 3 到 12 个模块
- 写完文件后只回复 DONE'''


def safe(n):
    return re.sub(r'[^A-Za-z0-9_.-]', '_', n)


def target_of(name):
    return os.path.join(OUTDIR, safe(name) + '.json').replace('\\', '/')


def projects():
    con = sqlite3.connect(DB, timeout=10)
    rows = con.execute(
        "SELECT p.name,p.path,(SELECT count(*) FROM module m WHERE m.project_id=p.id),p.loc "
        "FROM project p WHERE p.status!='deleted' AND p.kind!='decompiled' ORDER BY p.loc DESC"
    ).fetchall()
    con.close()
    return rows


def file_ready(name):
    f = target_of(name)
    if not os.path.exists(f) or os.path.getsize(f) < 30:
        return False
    try:
        raw = open(f, encoding='utf-8', errors='replace').read()
        m = re.search(r'\{.*\}', raw, re.S)
        if not m:
            return False
        d = json.loads(m.group(0))
        return isinstance(d.get('modules'), list) and len(d['modules']) > 0
    except Exception:
        return False


def resolve_rel(proj_path, rel):
    """把模型给的 rel 落到真实存在的路径上：目录或单文件都算模块。

    模型常犯两种错：把单文件模块写成文件名（addon.py）、把项目名重复嵌套
    （small/small/small）。这里逐级降级尝试，实在对不上就返回 None。
    """
    rel = str(rel or '').strip().strip('/').replace('\\', '/')
    if not rel:
        return None
    cand = os.path.join(proj_path, rel)
    if os.path.isdir(cand) or os.path.isfile(cand):
        return rel
    parts = rel.split('/')
    for i in range(1, len(parts)):                 # 去掉重复前缀
        sub = '/'.join(parts[i:])
        c = os.path.join(proj_path, *parts[i:])
        if os.path.isdir(c) or os.path.isfile(c):
            return sub
    c = os.path.join(proj_path, parts[-1])         # 只留最后一段
    if os.path.isdir(c) or os.path.isfile(c):
        return parts[-1]
    return None


def ingest(name):
    f = target_of(name)
    raw = open(f, encoding='utf-8', errors='replace').read()
    m = re.search(r'\{.*\}', raw, re.S)
    d = json.loads(m.group(0))
    con = sqlite3.connect(DB, timeout=15)
    row = con.execute("SELECT id,path FROM project WHERE name=?", (name,)).fetchone()
    if not row:
        con.close()
        return 0, 0
    pid, proj_path = row
    con.execute("DELETE FROM module WHERE project_id=?", (pid,))
    kept = 0
    seen = set()
    for m2 in d.get('modules', []):
        rel = resolve_rel(proj_path, m2.get('rel'))
        if not rel or rel in seen:
            continue
        seen.add(rel)
        try:
            loc = int(m2.get('loc') or 0)
        except Exception:
            loc = 0
        con.execute("INSERT OR REPLACE INTO module(project_id,rel_path,role,summary,loc) VALUES(?,?,?,?,?)",
                    (pid, rel, str(m2.get('role', 'src'))[:12], str(m2.get('summary', ''))[:120], loc))
        kept += 1
    con.commit()
    con.close()
    subprocess.run([PRODB, 'reindex'], capture_output=True, env=ENV)
    return kept, len(d.get('modules', []))


def dispatch_one(name, path, use_newtask=False):
    """默认不 newtask：同一个会话里连续发，Trae 自己带着上下文往下干。

    new_task 只在 --newtask 时用（它会重置当前会话，不适合连续派）。
    """
    f = target_of(name)
    if os.path.exists(f):
        os.remove(f)
    prompt = PROMPT.format(path=path, target=f, name=name)
    last = ''
    for attempt in range(3):
        c = td.connect()
        try:
            if use_newtask:
                if not td.new_task(c):
                    last = '新建任务失败'
                    time.sleep(2)
                    continue
                time.sleep(1.5)
            if td.send(c, prompt):
                return True, 'sent'
            last = '发送失败'
        except Exception as e:
            last = str(e)[:80]
        finally:
            try:
                c.ws.close()
            except Exception:
                pass
        time.sleep(2.5)
    return False, last


def main():
    argv = sys.argv[1:]
    only = argv[argv.index('--only') + 1] if '--only' in argv else None
    per_wait = int(argv[argv.index('--wait') + 1]) if '--wait' in argv else 300
    skip_done = '--resume' in argv

    plist = [p for p in projects() if not only or p[0] == only]
    if skip_done:
        plist = [p for p in plist if p[2] == 0]
    print(f'串行派发 {len(plist)} 个项目（每个跑完再下一个）', flush=True)

    ok = fail = 0
    for i, (name, path, _, loc) in enumerate(plist, 1):
        print(f'[{i}/{len(plist)}] {name} ({loc or 0:,} 行) ... ', end='', flush=True)
        t0 = time.time()
        try:
            good, msg = dispatch_one(name, path)
            if not good:
                fail += 1
                print(f'派发失败 {msg}', flush=True)
                continue
            # 串行：等这个项目的文件落地再派下一个
            while time.time() - t0 < per_wait:
                if file_ready(name):
                    break
                time.sleep(5)
            if not file_ready(name):
                fail += 1
                print(f'等 {per_wait}s 没出文件', flush=True)
                continue
            kept, total = ingest(name)
            ok += 1
            print(f'ok {time.time()-t0:.0f}s {kept}/{total} 模块', flush=True)
        except Exception as e:
            fail += 1
            print(f'ERR {str(e)[:100]}', flush=True)
        time.sleep(2)

    print(f'\n== 串行完成 ok={ok} fail={fail} ==', flush=True)


if __name__ == '__main__':
    main()
