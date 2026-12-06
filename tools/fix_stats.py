#!/usr/bin/env python3
"""补统计 loc/file_count/lang（带预算保护），并消歧重名。"""
import collections
import os
import sqlite3
import sys
import time

sys.stdout.reconfigure(encoding='utf-8', errors='replace')
_HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DB = os.environ.get('PRODB_DB', os.path.join(_HERE, 'data', 'prodb.db'))
CODE = {'.cs', '.cpp', '.cc', '.cxx', '.c', '.h', '.hpp', '.hxx', '.py', '.js', '.ts',
        '.jsx', '.tsx', '.java', '.kt', '.lua', '.rs', '.go', '.sh', '.ps1',
        '.glsl', '.hlsl', '.shader', '.compute'}
SKIP = {'.git', 'node_modules', 'Library', 'obj', 'bin', 'Build', 'Builds', 'Temp', 'Logs',
        '.venv', 'venv', '__pycache__', '.next', 'dist', 'target', '.idea', '.vs', 'packages',
        '.cache', '.gradle', 'Intermediate', 'DerivedDataCache', 'StreamingAssets'}
LANG = {'.cpp': 'cpp', '.cc': 'cpp', '.cxx': 'cpp', '.c': 'cpp', '.h': 'cpp', '.hpp': 'cpp',
        '.hxx': 'cpp', '.cs': 'cs', '.py': 'py', '.js': 'js', '.jsx': 'js', '.ts': 'ts',
        '.tsx': 'ts', '.lua': 'lua', '.java': 'java', '.rs': 'rs', '.go': 'go', '.sh': 'sh',
        '.kt': 'kt'}
MAX_FILES = 20000          # 单项目上限
MAX_SECONDS = 40           # 单项目时间预算


def scan(root):
    files = 0
    loc = 0
    byt = collections.Counter()
    t0 = time.time()
    stop = False
    for dp, dn, fn in os.walk(root):
        if stop:
            break
        dn[:] = [d for d in dn if d not in SKIP and not d.startswith('.')]
        for f in fn:
            if time.time() - t0 > MAX_SECONDS or files > MAX_FILES:
                stop = True
                break
            ext = os.path.splitext(f)[1].lower()
            p = os.path.join(dp, f)
            files += 1
            if ext in CODE:
                try:
                    sz = os.path.getsize(p)
                    byt[LANG.get(ext, ext)] += sz
                    if sz < (20 << 20):
                        with open(p, 'rb') as fh:
                            loc += fh.read().count(b'\n')
                except Exception:
                    pass
    return files, loc, ','.join(k for k, _ in byt.most_common(3)), stop


c = sqlite3.connect(DB, timeout=20)
rows = c.execute("select id,path,name from project where loc=0 or loc is null").fetchall()
print(f'补统计 {len(rows)} 个项目', flush=True)
for pid, path, name in rows:
    if not os.path.isdir(path):
        print(f'  ! {name}: 目录不存在', flush=True)
        continue
    f, l, lang, cut = scan(path)
    c.execute("update project set file_count=?, loc=?, lang=? where id=?", (f, l, lang, pid))
    c.commit()
    print(f"  {name[:26]:28} files={f:>6} loc={l:>9,} {lang}{' [截断]' if cut else ''}", flush=True)

dups = [r[0] for r in c.execute("select name from project group by name having count(*)>1")]
n = 0
for nm in dups:
    for pid, path in c.execute("select id,path from project where name=?", (nm,)).fetchall():
        parent = os.path.basename(os.path.dirname(path.rstrip('/')))
        c.execute("update project set name=? where id=?", (f'{parent}/{nm}', pid))
        n += 1
c.commit()
print(f'\n消歧 {n} 个项目, 重名组: {dups}', flush=True)

print('\n最终:', c.execute("select count(*), sum(loc), (select count(*) from module) from project").fetchone(), flush=True)
c.close()
