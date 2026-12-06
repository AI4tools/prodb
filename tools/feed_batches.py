#!/usr/bin/env python3
"""分批喂清单给 Trae 做浓缩，逐批入库。

流程（防偷懒）：
  1. 读 docs/projects_list.json（Trae 自己列的清单）
  2. 每批 BATCH 个项目，只把「path + name + kind」喂过去
  3. 它针对这几个项目写 docs/浓缩/batch_<i>.json
  4. 解析 → 写 project / keyword / module 表 → reindex

用法：
  python tools/feed_batches.py --batch 4            # 从第 0 批开始
  python tools/feed_batches.py --batch 4 --from 3   # 续跑
  python tools/feed_batches.py --dry                # 只打印将要发的 prompt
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
LIST = os.environ.get("FEED_LIST") or os.path.join(ROOT, "docs", "projects_list.json")
OUTDIR = os.path.join(ROOT, 'docs', 'batches')
os.makedirs(OUTDIR, exist_ok=True)

import importlib.util
_spec = importlib.util.spec_from_file_location('trae_drive', os.path.join(ROOT, 'tools', 'trae_drive.py'))
td = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(td)

PROMPT = '''下面这几个项目，每个都给出浓缩卡片。你要自己去读它们的内容，不要只凭路径猜。

{list}

对每一个项目输出：
- path（原样抄）
- purpose：一句话中文，40 字内，说清它是干什么的
- keywords：8-15 个检索词（功能名 / 技术栈 / 领域名）
- modules：3-12 个成体系的子系统，每个 {{"rel":"相对项目根的路径","summary":"一句话中文","role":"src|test|tool|editor|docs","loc":行数}}
- how_to_run：怎么跑起来，有真实证据才写，没有就空字符串
- key_logic：核心逻辑 3 句以内
- gotchas：已知的坑，没有就空字符串

只写这几个项目，不要多写。
写到文件：{target}
格式：{{"projects":[{{...同上下字段...,"modules":[...]}}]}}
写完只回复 DONE。'''


def load_list():
    d = json.load(open(LIST, encoding='utf-8'))
    return d.get('projects', [])


def resolve_rel(proj_path, rel):
    rel = str(rel or '').strip().strip('/').replace('\\', '/')
    if not rel:
        return None
    c = os.path.join(proj_path, rel)
    if os.path.isdir(c) or os.path.isfile(c):
        return rel
    parts = rel.split('/')
    for i in range(1, len(parts)):
        c = os.path.join(proj_path, *parts[i:])
        if os.path.isdir(c) or os.path.isfile(c):
            return '/'.join(parts[i:])
    c = os.path.join(proj_path, parts[-1])
    if os.path.isdir(c) or os.path.isfile(c):
        return parts[-1]
    return None


def upsert(d):
    """把一个项目卡片写进库（project + keyword + module）。"""
    path = (d.get('path') or '').replace('\\', '/').rstrip('/')
    name = d.get('name') or os.path.basename(path)
    con = sqlite3.connect(DB, timeout=15)
    row = con.execute("SELECT id FROM project WHERE path=?", (path,)).fetchone()
    kv = [('name', name), ('kind', d.get('kind') or 'other'),
          ('purpose', d.get('purpose') or ''), ('origin', 'ai')]
    for k in ('how_to_run', 'key_logic', 'gotchas'):
        if d.get(k):
            kv.append((k, str(d[k])[:500]))
    if row:
        pid = row[0]
        sets = ','.join(f'{k}=?' for k, _ in kv)
        con.execute(f"UPDATE project SET {sets}, updated_at=strftime('%Y-%m-%dT%H:%M:%S','now','localtime') WHERE id=?",
                    [v for _, v in kv] + [pid])
    else:
        cols = ','.join(k for k, _ in kv)
        marks = ','.join('?' for _ in kv)
        con.execute(f"INSERT INTO project(path,{cols}) VALUES(?,{marks})",
                    [path] + [v for _, v in kv])
        pid = con.execute("SELECT last_insert_rowid()").fetchone()[0]

    kws = [str(k).strip() for k in (d.get('keywords') or []) if str(k).strip()]
    for t in kws:
        con.execute("INSERT INTO keyword(project_id,term,source) VALUES(?,?,'ai') "
                    "ON CONFLICT(project_id,term) DO NOTHING", (pid, t))

    con.execute("DELETE FROM module WHERE project_id=?", (pid,))
    nmod = 0
    seen = set()
    for m in d.get('modules') or []:
        rel = resolve_rel(path, m.get('rel'))
        if not rel or rel in seen:
            continue
        seen.add(rel)
        try:
            loc = int(m.get('loc') or 0)
        except Exception:
            loc = 0
        con.execute("INSERT OR REPLACE INTO module(project_id,rel_path,role,summary,loc) VALUES(?,?,?,?,?)",
                    (pid, rel, str(m.get('role', 'src'))[:12], str(m.get('summary', ''))[:120], loc))
        nmod += 1
    con.commit()
    con.close()
    return pid, nmod, len(kws)


def main():
    argv = sys.argv[1:]
    BATCH = int(argv[argv.index('--batch') + 1]) if '--batch' in argv else 4
    start = int(argv[argv.index('--from') + 1]) if '--from' in argv else 0
    only = int(argv[argv.index('--only') + 1]) if '--only' in argv else None
    dry = '--dry' in argv
    wait_s = int(argv[argv.index('--wait') + 1]) if '--wait' in argv else 420

    plist = load_list()
    chunks = [plist[i:i + BATCH] for i in range(0, len(plist), BATCH)]
    print(f'共 {len(plist)} 个项目，{len(chunks)} 批，每批 {BATCH} 个', flush=True)

    ok = fail = 0
    for bi in range(start, len(chunks)):
        if only is not None and bi != only:
            continue
        chunk = chunks[bi]
        target = os.path.join(OUTDIR, f'batch_{bi:02d}.json').replace('\\', '/')
        lines = '\n'.join(f"- {p['path']}  |  名字:{p.get('name','')}  |  类型:{p.get('kind','')}" for p in chunk)
        prompt = PROMPT.format(list=lines, target=target)
        print(f'\n[批 {bi+1}/{len(chunks)}] {len(chunk)} 个项目', flush=True)
        if dry:
            print(prompt[:600]); continue
        if os.path.exists(target):
            os.remove(target)
        try:
            c = td.connect()
            base = td.last_reply(c)
            base_n = json.loads(base)['n'] if base else 0
            sent = td.send(c, prompt)
            c.ws.close()
            if not sent:
                print('  发送失败'); fail += 1; continue
            t0 = time.time()
            while time.time() - t0 < wait_s:
                if os.path.exists(target) and os.path.getsize(target) > 40:
                    time.sleep(3)
                    break
                time.sleep(6)
            if not os.path.exists(target):
                print(f'  等 {wait_s}s 无产物'); fail += 1; continue
            raw = open(target, encoding='utf-8', errors='replace').read()
            m = re.search(r'\{.*\}', raw, re.S)
            d = json.loads(m.group(0))
            for pd in d.get('projects', []):
                pid, nmod, nkw = upsert(pd)
                print(f"  ✓ {pd.get('name','?'):22} id={pid} kw={nkw} mod={nmod}", flush=True)
            ok += 1
            subprocess.run([PRODB, 'reindex'], capture_output=True, env=ENV)
        except Exception as e:
            print(f'  ERR {str(e)[:120]}')
            fail += 1
        time.sleep(2)
    print(f'\n== 批次完成 ok={ok} fail={fail} ==')


if __name__ == '__main__':
    main()
