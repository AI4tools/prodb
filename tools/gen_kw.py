#!/usr/bin/env python3
"""用外部 AI 编辑器的免费额度，批量给 prodb 项目生成 purpose / kind / keywords。

后端（--backend）：
  codebuddy  CodeBuddy CLI 无头模式（默认 hy4flash，免费额度）
  zcode      ZCode 桌面版（CDP 9224）
  trae       Trae 国际版（CDP 9225）

用法：
  python tools/gen_kw.py --all [--limit N] [--dry]
  python tools/gen_kw.py maaproject jxgy2 [--dry]
  python tools/gen_kw.py --all --backend zcode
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
NODE = os.environ.get('NODE_BIN', 'node')
CB_ENTRY = os.environ.get('CODEBUDDY_ENTRY', 'codebuddy')   # 需要时用 env 指定 CLI 入口
MODEL = os.environ.get('GEN_MODEL', 'hy4flash')

PROMPT_HEAD = '''你在给一个代码项目打检索标签，供日后"我想找某个功能在哪个项目"时检索。

只输出一个 JSON 对象。不要解释，不要 markdown 围栏，不要列思考过程。

格式：
{"purpose":"一句话中文说明这个项目是干什么的，40字以内","kind":"game|web|engine|datapack|decompiled|doc|tool|lib|other 里选一个","keywords":["8到15个检索词，中英混合，要包含功能名、技术栈、业务领域名"],"confidence":0.0到1.0之间的小数}

材料如下：
'''


def run(args, **kw):
    return subprocess.run(args, capture_output=True, env=ENV, **kw)


def material(ref):
    r = run([PRODB, 'material', ref])
    return r.stdout.decode('utf-8', 'replace')


def ask_codebuddy(prompt, tag):
    p = subprocess.run(
        [NODE, CB_ENTRY, '-p', '-', '--model', MODEL, '-y',
         '--permission-mode', 'plan', '--session-id', f'cb-kw-{tag}'],
        input=prompt.encode('utf-8'), capture_output=True, env=ENV, timeout=300)
    return (p.stdout or b'').decode('utf-8', 'replace') + '\n' + (p.stderr or b'').decode('utf-8', 'replace')


def ask_trae(prompt, tag):
    """Trae 国际版：走 tools/trae_drive.py 的 CDP 驱动（端口 9225）。"""
    import importlib.util
    p = os.path.join(ROOT, 'tools', 'trae_drive.py')
    spec = importlib.util.spec_from_file_location('trae_drive', p)
    td = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(td)
    c = td.connect()
    try:
        if not td.send(c, prompt):
            raise RuntimeError('未发出：输入框有残留')
        r = td.wait_done(c, 420)
    finally:
        try:
            c.ws.close()
        except Exception:
            pass
    if not r:
        raise RuntimeError('Trae 没拿到回复（是否未登录/额度用完？）')
    return json.loads(r)['text']


def ask(prompt, tag, backend):
    if backend == 'codebuddy':
        return ask_codebuddy(prompt, tag)
    if backend == 'trae':
        return ask_trae(prompt, tag)
    raise SystemExit(f'unknown backend: {backend}（可选 codebuddy / trae）')


def parse_json(text):
    """从模型输出里挖出第一个完整 JSON 对象。"""
    if not text:
        raise ValueError('空输出')
    m = re.search(r'```(?:json)?\s*(\{.*?\})\s*```', text, re.S)
    cands = [m.group(1)] if m else []
    i, j = text.find('{'), text.rfind('}')
    if i >= 0 and j > i:
        cands.append(text[i:j + 1])
    for c in cands:
        try:
            return json.loads(c)
        except Exception:
            continue
    raise ValueError('没有合法 JSON: ' + text[:200].replace('\n', ' '))


def current_row(ref):
    try:
        con = sqlite3.connect(DB, timeout=10)
        r = con.execute("SELECT origin, purpose FROM project WHERE name=? OR path=?",
                        (ref, ref)).fetchone()
        con.close()
        return r
    except Exception:
        return None


def write_back(ref, d, model, kw_only=False):
    # 保护人工写过的 purpose：origin=human 且非空时不覆盖，只补关键词
    cur = current_row(ref)
    protect_purpose = bool(cur and cur[0] == 'human' and (cur[1] or '').strip())

    args = [PRODB, 'set', ref, '--origin', 'ai']
    if not kw_only:
        if d.get('purpose') and not protect_purpose:
            args += ['--purpose', str(d['purpose'])[:200]]
        if d.get('kind'):
            args += ['--kind', str(d['kind'])]
        if d.get('confidence') is not None:
            args += ['--confidence', f"{float(d['confidence']):.2f}"]
    kws = [str(k).strip() for k in (d.get('keywords') or []) if str(k).strip()]
    if kws:
        args += ['--add-keywords', ','.join(kws[:20])]
    r = run(args)
    ok = r.returncode == 0
    # 台账
    try:
        con = sqlite3.connect(DB, timeout=10)
        con.execute(
            "INSERT INTO ai_job(project_id,kind,status,model,resp_excerpt,finished_at) "
            "SELECT id,'keywords',?,?,?,strftime('%Y-%m-%dT%H:%M:%S','now','localtime') "
            "FROM project WHERE name=? OR path=?",
            ('done' if ok else 'failed', model, json.dumps(d, ensure_ascii=False)[:500], ref, ref))
        con.commit()
        con.close()
    except Exception as e:
        print(f'   [warn] ai_job 写入失败: {e}')
    if not ok:
        raise RuntimeError(r.stderr.decode('utf-8', 'replace')[:300])
    return len(kws)


def main():
    argv = sys.argv[1:]
    dry = '--dry' in argv
    backend = 'codebuddy'
    if '--backend' in argv:
        backend = argv[argv.index('--backend') + 1]
    limit = None
    if '--limit' in argv:
        limit = int(argv[argv.index('--limit') + 1])
    rest = [a for a in argv if not a.startswith('--')
            and a not in (backend, str(limit) if limit else '')]

    if '--all' in argv:
        con = sqlite3.connect(DB, timeout=10)
        sql = ("SELECT name FROM project WHERE status='active' AND ("
               "purpose IS NULL OR trim(purpose)='' OR origin='scan' OR "
               "id NOT IN (SELECT project_id FROM keyword)) ORDER BY id")
        if limit:
            sql += f' LIMIT {limit}'
        refs = [r[0] for r in con.execute(sql)]
        con.close()
    else:
        refs = rest
    if not refs:
        raise SystemExit(__doc__)

    print(f'backend={backend} model={MODEL} targets={len(refs)} dry={dry}')
    okn = failn = 0
    for i, ref in enumerate(refs, 1):
        print(f'[{i}/{len(refs)}] {ref} ... ', end='', flush=True)
        t0 = time.time()
        try:
            mat = material(ref)
            if not mat.strip():
                print('SKIP 无材料'); continue
            prompt = PROMPT_HEAD + mat
            if dry:
                print(f'\n--- PROMPT ---\n{prompt[:800]}\n--- END ---')
                continue
            out = ask(prompt, re.sub(r'[^A-Za-z0-9]', '', ref)[:24], backend)
            d = parse_json(out)
            n = write_back(ref, d, f'{backend}:{MODEL}', kw_only=('--kw-only' in argv))
            dt = time.time() - t0
            print(f'ok {dt:.0f}s kw={n} | {str(d.get("purpose", ""))[:40]}')
            okn += 1
        except Exception as e:
            print(f'FAIL: {str(e)[:150]}')
            failn += 1
        time.sleep(1.0)
    print(f'\n== done: ok={okn} fail={failn} ==')
    return 0 if failn == 0 else 2


if __name__ == '__main__':
    sys.exit(main())
