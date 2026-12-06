#!/usr/bin/env python3
"""从项目目录里刨出「成体系的模块」→ AI 写一句话 → 入 module 表。

阶段：
  python tools/build_modules.py discover          # 只看候选，不调 AI
  python tools/build_modules.py gen [--backend X] # 调 AI 生成摘要并写库
  python tools/build_modules.py gen --only jxgy2  # 只做一个项目

判定「成体系」：
  · 该目录下 >=3 个代码文件且 >=150 行
  · 排除第三方（Packages/、Plugins/、ThirdParty/、vendor/、External/…）
  · 同构兄弟目录（>=3 个，如 alas/campaign/event_*）合并成一条
  · 每个项目按行数取前 MAX_MODULES 个
"""
import json
import os
import re
import sqlite3
import subprocess
import sys

sys.stdout.reconfigure(encoding='utf-8', errors='replace')

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PRODB = os.path.join(ROOT, 'build', 'prodb.exe').replace('\\', '/')
DB = os.environ.get('PRODB_DB', os.path.join(ROOT, 'data', 'prodb.db')).replace('\\', '/')
ENV = dict(os.environ, PRODB_DB=DB)
NODE = os.environ.get('NODE_BIN', 'node')
CB_ENTRY = os.environ.get('CODEBUDDY_ENTRY', 'codebuddy')   # 需要时用 env 指定 CLI 入口
MODEL = os.environ.get('GEN_MODEL', 'hy4flash')

MAX_MODULES = 12          # 每项目上限
MAX_DEPTH = 4             # 从项目根往下几层
MIN_FILES = 3
MIN_LOC = 150

CODE = {'.cs', '.cpp', '.cc', '.cxx', '.c', '.h', '.hpp', '.hxx', '.py', '.js', '.ts',
        '.jsx', '.tsx', '.java', '.kt', '.lua', '.rs', '.go', '.sh', '.ps1',
        '.glsl', '.hlsl', '.shader', '.compute', '.asmdef'}
DOC = {'.md', '.markdown', '.txt', '.rst'}
SKIP_DIR = {'.git', 'node_modules', 'Library', 'obj', 'bin', 'Build', 'Builds', 'Temp',
            'Logs', '.venv', 'venv', '__pycache__', '.next', 'dist', 'target', '.idea',
            '.vs', 'packages', '.cache', '.gradle', 'Intermediate', 'DerivedDataCache',
            'StreamingAssets', '.trae', '.vscode'}
# 第三方/资源商店：出现即整枝剪掉
VENDOR = ('packages/', 'plugins/', 'thirdparty/', 'third_party/', 'third-party/', 'vendor/',
          'external/', 'extern/', 'dependencies/', 'com.unity.', 'textmesh pro/',
          'easy weapons/', 'presets/', 'samples/')


def loc_of(path, cap=400):
    n = 0
    try:
        with open(path, 'rb') as f:
            while True:
                b = f.read(262144)
                if not b:
                    break
                n += b.count(b'\n')
    except Exception:
        pass
    return n


def survey(root, budget_files=6000):
    """返回 [(rel_path, n_files, n_loc, kind)]，已按最上层去重。"""
    rows = []
    seen_files = 0
    for dp, dn, fn in os.walk(root):
        rel_full = os.path.relpath(dp, root).replace('\\', '/')
        depth = 0 if rel_full == '.' else rel_full.count('/') + 1
        dn[:] = [x for x in dn if x not in SKIP_DIR and not x.startswith('.')]
        if depth > MAX_DEPTH:
            dn[:] = []
            continue
        if rel_full == '.':
            continue
        low = rel_full.lower() + '/'
        if any(v in low for v in VENDOR):
            dn[:] = []
            continue
        code = [f for f in fn if os.path.splitext(f)[1].lower() in CODE]
        if len(code) < MIN_FILES:
            continue
        seen_files += len(code)
        if seen_files > budget_files:
            break
        total = sum(loc_of(os.path.join(dp, f)) for f in code[:300])
        if total >= MIN_LOC:
            rows.append([rel_full, len(code), total])

    # 同构兄弟合并：父目录下 >=3 个兄弟且各 < 1200 行 → 合并成父目录一条
    by_parent = {}
    for r in rows:
        parent = r[0].rsplit('/', 1)[0] if '/' in r[0] else ''
        by_parent.setdefault(parent, []).append(r)
    merged, drop = [], set()
    for parent, kids in by_parent.items():
        small = [k for k in kids if k[2] < 1200]
        if parent and len(kids) >= 3 and len(small) >= 3:
            total = sum(k[2] for k in kids)
            nf = sum(k[1] for k in kids)
            merged.append([parent, nf, total, f'({len(kids)} 个同类子目录)'])
            for k in kids:
                drop.add(k[0])

    out = [r for r in rows if r[0] not in drop] + merged
    # 去重：某条被别的条包含则丢弃
    out.sort(key=lambda r: (r[0].count('/'), -r[2]))
    kept = []
    for r in out:
        if any(k[0] == r[0] or r[0].startswith(k[0] + '/') for k in kept):
            continue
        kept.append(r)
    return sorted(kept, key=lambda r: -r[2])[:MAX_MODULES]


def role_of(rel):
    l = rel.lower()
    if 'test' in l or 'spec' in l:
        return 'test'
    if 'doc' in l or 'example' in l:
        return 'docs'
    if 'tool' in l or 'script' in l:
        return 'tool'
    if 'editor' in l:
        return 'editor'
    return 'src'


def projects():
    con = sqlite3.connect(DB, timeout=10)
    rows = con.execute(
        "SELECT name, path, kind FROM project WHERE status!='deleted' AND kind!='decompiled' ORDER BY id"
    ).fetchall()
    con.close()
    return rows


def discover(only=None):
    res = {}
    for name, path, kind in projects():
        if only and name != only:
            continue
        if not os.path.isdir(path):
            print(f'  ! {name}: 目录不存在 {path}')
            continue
        mods = survey(path)
        res[name] = {'path': path, 'kind': kind,
                     'modules': [{'rel': r[0], 'files': r[1], 'loc': r[2],
                                  'note': r[3] if len(r) > 3 else '', 'role': role_of(r[0])}
                                 for r in mods]}
    return res


PROMPT = '''你在给一个工程的内部模块写「一句话定位」，供日后检索"某个功能实现在哪个模块"。

下面是该工程里成体系的子目录（格式：路径 | 代码文件数 | 代码行数）：

__LIST__

请为**每一个**子目录写一句话中文说明（<=30字），说清它负责什么系统/功能。
判断依据只能是路径名、文件数、行数和你对该技术的常识；拿不准就写"疑似…"。

只输出 JSON，不要解释、不要围栏：
{"modules":[{"rel":"原样抄路径","summary":"一句话"}]}'''


def ask(prompt, tag, backend):
    if backend == 'codebuddy':
        p = subprocess.run(
            [NODE, CB_ENTRY, '-p', '-', '--model', MODEL, '-y',
             '--permission-mode', 'plan', '--session-id', f'cb-mod-{tag}'],
            input=prompt.encode('utf-8'), capture_output=True, env=ENV, timeout=300)
        return (p.stdout or b'').decode('utf-8', 'replace') + '\n' + (p.stderr or b'').decode('utf-8', 'replace')
    if backend == 'trae':
        import importlib.util
        spec = importlib.util.spec_from_file_location('trae_drive', os.path.join(ROOT, 'tools', 'trae_drive.py'))
        td = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(td)
        c = td.connect()
        try:
            if not td.send(c, prompt):
                raise RuntimeError('未发出')
            r = td.wait_done(c, 420)
        finally:
            try:
                c.ws.close()
            except Exception:
                pass
        if not r:
            raise RuntimeError('没拿到回复')
        return json.loads(r)['text']
    raise SystemExit(f'unknown backend {backend}')


def parse_json(text):
    m = re.search(r'```(?:json)?\s*(\{.*?\})\s*```', text, re.S)
    for c in ([m.group(1)] if m else []) + [text[text.find('{'):text.rfind('}') + 1]]:
        try:
            return json.loads(c)
        except Exception:
            continue
    raise ValueError('没 JSON: ' + text[:160].replace('\n', ' '))


def write_modules(proj_name, mods):
    con = sqlite3.connect(DB, timeout=15)
    pid = con.execute("SELECT id FROM project WHERE name=?", (proj_name,)).fetchone()
    if not pid:
        con.close()
        raise RuntimeError('项目不存在')
    pid = pid[0]
    con.execute("DELETE FROM module WHERE project_id=?", (pid,))
    for m in mods:
        con.execute(
            "INSERT OR REPLACE INTO module(project_id,rel_path,role,summary,loc) VALUES(?,?,?,?,?)",
            (pid, m['rel'], m.get('role', 'src'), m.get('summary', ''), m.get('loc', 0)))
    con.commit()
    con.close()
    # 重建 FTS（模块摘要拼进项目的检索文本）
    subprocess.run([PRODB, 'reindex'], capture_output=True, env=ENV)
    return len(mods)


def gen(backend='codebuddy', only=None):
    disc = discover(only)
    total_mods = total_ok = total_fail = 0
    for i, (name, info) in enumerate(disc.items(), 1):
        mods = info['modules']
        if not mods:
            print(f'[{i}/{len(disc)}] {name}: 无候选，跳过')
            continue
        listing = '\n'.join(f"{m['rel']} | {m['files']} 文件 | {m['loc']} 行" for m in mods)
        prompt = PROMPT.replace('__LIST__', listing)
        print(f"[{i}/{len(disc)}] {name} ({len(mods)} 个模块) ... ", end='', flush=True)
        try:
            out = ask(prompt, re.sub(r'[^A-Za-z0-9]', '', name)[:20], backend)
            d = parse_json(out)
            smap = {}
            for e in d.get('modules', []):
                rel = str(e.get('rel', '')).strip().strip('/')
                if rel:
                    smap[rel] = str(e.get('summary', '')).strip()
            for m in mods:
                m['summary'] = smap.get(m['rel'], '') or f"（{m['loc']} 行的模块）"
            write_modules(name, mods)
            total_mods += len(mods)
            total_ok += 1
            print(f'ok {len(mods)} 个')
        except Exception as e:
            total_fail += 1
            print(f'FAIL: {str(e)[:120]}')
    print(f'\n== projects ok={total_ok} fail={total_fail} | modules={total_mods} ==')


if __name__ == '__main__':
    cmd = sys.argv[1] if len(sys.argv) > 1 else 'discover'
    backend = 'codebuddy'
    if '--backend' in sys.argv:
        backend = sys.argv[sys.argv.index('--backend') + 1]
    only = None
    if '--only' in sys.argv:
        only = sys.argv[sys.argv.index('--only') + 1]

    if cmd == 'discover':
        d = discover(only)
        tot = sum(len(v['modules']) for v in d.values())
        print(f'项目 {len(d)} 个，候选模块 {tot} 个\n')
        for name, info in d.items():
            print(f"{name}（{len(info['modules'])}）")
            for m in info['modules']:
                print(f"   {m['loc']:>8,} 行 {m['files']:>3} 文件 [{m['role']:6}] {m['rel']} {m['note']}")
        open(os.path.join(ROOT, 'docs', 'modules.json'), 'w', encoding='utf-8').write(
            json.dumps(d, ensure_ascii=False, indent=1))
    elif cmd == 'gen':
        gen(backend, only)
    else:
        raise SystemExit(__doc__)
