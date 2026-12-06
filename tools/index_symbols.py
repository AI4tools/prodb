#!/usr/bin/env python3
"""把代码符号（类/函数/接口/枚举）抽到 symbol 表，让检索能到「文件:行」。

不用 ctags，纯正则——宁可漏报也不误报大段正文。

用法：
  python tools/index_symbols.py --only jxgy2-ui-conform
  python tools/index_symbols.py --all
"""
import os
import re
import sqlite3
import sys
import time

sys.stdout.reconfigure(encoding='utf-8', errors='replace')
_HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DB = os.environ.get('PRODB_DB', os.path.join(_HERE, 'data', 'prodb.db')).replace('\\', '/')

SKIP = {'.git', 'node_modules', 'Library', 'obj', 'bin', 'Build', 'Builds', 'Temp', 'Logs',
        '.venv', 'venv', '__pycache__', '.next', 'dist', 'target', '.idea', '.vs', '.cache',
        'Intermediate', 'DerivedDataCache', 'StreamingAssets'}
CODES = {'.cs', '.cpp', '.cc', '.cxx', '.c', '.h', '.hpp', '.hxx', '.py', '.js', '.ts',
         '.jsx', '.tsx', '.java', '.go', '.lua', '.kt', '.rs'}
MAX_FILES = 6000
MAX_SYMBOLS = 30000

# (kind, regex, need container)
RULES = {
    '.cs': [(re.compile(r'^\s*(?:(?:public|private|protected|internal|static|sealed|abstract|partial|readonly|unsafe|new)\s+)*(class|struct|interface|enum|record)\s+(\w+)'), 'container'),
            (re.compile(r'^\s*(?:(?:public|private|protected|internal|static|virtual|override|abstract|async|sealed|extern|unsafe|partial|new)\s+)+(?:[\w<>\[\],\.\?]+\s+)?(\w+)\s*\('), 'method')],
    '.py': [(re.compile(r'^\s*class\s+(\w+)'), 'class'),
            (re.compile(r'^\s*(?:async\s+)?def\s+(\w+)'), 'func')],
    '.js': [(re.compile(r'^\s*(?:export\s+)?(?:default\s+)?class\s+(\w+)'), 'class'),
            (re.compile(r'^\s*(?:export\s+)?(?:async\s+)?function\s+(\w+)'), 'func'),
            (re.compile(r'^\s*(?:export\s+)?const\s+(\w+)\s*=\s*(?:async\s*)?\('), 'func')],
    '.go': [(re.compile(r'^func\s+(?:\([^)]*\)\s*)?(\w+)'), 'func'),
            (re.compile(r'^type\s+(\w+)\s+(struct|interface)'), 'type')],
    '.java': [(re.compile(r'^\s*(?:(?:public|private|protected|static|final|abstract)\s+)*(class|interface|enum)\s+(\w+)'), 'container')],
}
RULES['.ts'] = RULES['.js']
RULES['.tsx'] = RULES['.js']
RULES['.jsx'] = RULES['.js']
RULES['.cpp'] = RULES['.h'] = RULES['.hpp'] = RULES['.c'] = RULES['.cc'] = RULES['.cxx'] = [
    (re.compile(r'^\s*(class|struct|enum|union)\s+(\w+)'), 'container'),
    (re.compile(r'^\s*(?:namespace)\s+(\w+)'), 'namespace'),
]
RULES['.lua'] = [(re.compile(r'^\s*(?:local\s+)?function\s+([\w\.:]+)'), 'func')]
RULES['.kt'] = RULES['.java']
RULES['.rs'] = [(re.compile(r'^\s*(?:pub\s+)?(?:struct|enum|trait)\s+(\w+)'), 'container'),
                (re.compile(r'^\s*(?:pub\s+)?(?:async\s+)?fn\s+(\w+)'), 'func')]


def index_project(pid, root):
    rows = []
    files = 0
    t0 = time.time()
    for dp, dn, fn in os.walk(root):
        if files > MAX_FILES or len(rows) > MAX_SYMBOLS or time.time() - t0 > 120:
            break
        dn[:] = [d for d in dn if d not in SKIP and not d.startswith('.')]
        for f in fn:
            ext = os.path.splitext(f)[1].lower()
            if ext not in RULES or files > MAX_FILES:
                continue
            p = os.path.join(dp, f)
            rel = os.path.relpath(p, root).replace('\\', '/')
            files += 1
            try:
                with open(p, encoding='utf-8', errors='replace') as fh:
                    lines = fh.readlines()
            except Exception:
                continue
            cur_class = None
            for i, raw in enumerate(lines, 1):
                s = raw.rstrip('\n')
                if len(s) > 300:
                    continue
                for rx, kind in RULES[ext]:
                    m = rx.match(s)
                    if not m:
                        continue
                    if kind == 'container':
                        name = m.group(m.lastindex)      # 取最后一个捕获组（名字）
                        real_kind = m.group(1).lower() if m.lastindex >= 2 else 'class'
                        cur_class = name
                        rows.append((pid, rel, i, real_kind, name, None, s.strip()[:200]))
                    elif kind == 'namespace':
                        cur_class = m.group(1)
                    else:
                        name = m.group(1)
                        rows.append((pid, rel, i, kind, name, cur_class, s.strip()[:200]))
                    break
    return files, rows


def main():
    argv = sys.argv[1:]
    only = argv[argv.index('--only') + 1] if '--only' in argv else None
    con = sqlite3.connect(DB, timeout=30)
    con.execute("PRAGMA synchronous=OFF")
    q = "SELECT id,path,name FROM project WHERE status!='deleted' AND kind!='decompiled'"
    if only:
        q += f" AND name='{only}'"
    projs = con.execute(q).fetchall()
    print(f'索引 {len(projs)} 个项目的符号', flush=True)
    total = 0
    for pid, path, name in projs:
        if not os.path.isdir(path):
            continue
        con.execute("DELETE FROM symbol WHERE project_id=?", (pid,))
        files, rows = index_project(pid, path)
        con.executemany(
            "INSERT INTO symbol(project_id,file,line,kind,name,container,sig) VALUES(?,?,?,?,?,?,?)",
            rows)
        con.commit()
        total += len(rows)
        print(f'  {name:26} {files:>5} 文件 {len(rows):>6} 符号', flush=True)
    print(f'\n合计 {total} 个符号', flush=True)
    con.close()


if __name__ == '__main__':
    main()
