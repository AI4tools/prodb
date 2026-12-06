#!/usr/bin/env python3
"""派 Trae 自己去项目里探索模块，读它写出的 JSON 入库。

它自己读文件/目录，我们只给路径和输出约定，不用喂目录列表。

用法：
  python tools/gen_modules_agent.py --only jxgy2      # 单项目
  python tools/gen_modules_agent.py --all             # 全部（后台跑）
  python tools/gen_modules_agent.py --all --skip-done # 已有模块的跳过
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


def safe(name):
    return re.sub(r'[^A-Za-z0-9_.-]', '_', name)


def projects(only=None):
    con = sqlite3.connect(DB, timeout=10)
    rows = con.execute(
        "SELECT name, path, kind FROM project WHERE status!='deleted' AND kind!='decompiled' ORDER BY id"
    ).fetchall()
    con.close()
    return [r for r in rows if not only or r[0] == only]


def has_modules(name):
    con = sqlite3.connect(DB, timeout=10)
    n = con.execute("SELECT count(*) FROM module m JOIN project p ON p.id=m.project_id WHERE p.name=?",
                    (name,)).fetchone()[0]
    con.close()
    return n > 0


def write_modules(name, d):
    con = sqlite3.connect(DB, timeout=15)
    row = con.execute("SELECT id, path FROM project WHERE name=?", (name,)).fetchone()
    if not row:
        con.close()
        raise RuntimeError('项目不在库里')
    pid, proj_path = row
    con.execute("DELETE FROM module WHERE project_id=?", (pid,))
    kept = 0
    for m in d.get('modules', []):
        rel = str(m.get('rel', '')).strip().strip('/').replace('\\', '/')
        if not rel:
            continue
        # 校验 rel 真的是项目下的目录（防止模型编路径）
        if not os.path.isdir(os.path.join(proj_path, rel)):
            continue
        loc = m.get('loc')
        try:
            loc = int(loc)
        except Exception:
            loc = 0
        con.execute("INSERT OR REPLACE INTO module(project_id,rel_path,role,summary,loc) VALUES(?,?,?,?,?)",
                    (pid, rel, str(m.get('role', 'src'))[:12], str(m.get('summary', ''))[:120], loc))
        kept += 1
    con.commit()
    con.close()
    subprocess.run([PRODB, 'reindex'], capture_output=True, env=ENV)
    return kept, len(d.get('modules', []))


def run_one(name, path, timeout=300):
    target = os.path.join(OUTDIR, safe(name) + '.json').replace('\\', '/')
    if os.path.exists(target):
        os.remove(target)
    prompt = PROMPT.format(path=path, target=target, name=name)

    c = td.connect()
    try:
        base = td.last_reply(c)
        base_n = json.loads(base)['n'] if base else 0
        if not td.send(c, prompt):
            return False, '发送失败（输入框有残留）'
        t0 = time.time()
        while time.time() - t0 < timeout:
            if os.path.exists(target) and os.path.getsize(target) > 30:
                break
            time.sleep(5)
        else:
            return False, f'{timeout}s 内没出文件'
    finally:
        try:
            c.ws.close()
        except Exception:
            pass

    time.sleep(1)
    raw = open(target, encoding='utf-8', errors='replace').read()
    m = re.search(r'\{.*\}', raw, re.S)
    if not m:
        return False, '文件里没有 JSON'
    try:
        d = json.loads(m.group(0))
    except Exception as e:
        return False, f'JSON 解析失败: {e}'
    kept, total = write_modules(name, d)
    return True, f'{kept}/{total} 个模块（丢弃 {total-kept} 个不存在的路径）'


def main():
    argv = sys.argv[1:]
    only = argv[argv.index('--only') + 1] if '--only' in argv else None
    skip_done = '--skip-done' in argv
    plist = projects(only)
    print(f'目标 {len(plist)} 个项目')
    ok = fail = 0
    for i, (name, path, kind) in enumerate(plist, 1):
        if skip_done and has_modules(name):
            print(f'[{i}/{len(plist)}] {name}: 已有模块，跳过')
            continue
        print(f'[{i}/{len(plist)}] {name} ... ', end='', flush=True)
        t0 = time.time()
        try:
            good, msg = run_one(name, path)
            dt = time.time() - t0
            if good:
                ok += 1
                print(f'ok {dt:.0f}s {msg}')
            else:
                fail += 1
                print(f'FAIL {dt:.0f}s {msg}')
        except Exception as e:
            fail += 1
            print(f'ERR {str(e)[:120]}')
        time.sleep(2)
    print(f'\n== ok={ok} fail={fail} ==')


if __name__ == '__main__':
    main()
