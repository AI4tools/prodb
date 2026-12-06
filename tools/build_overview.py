#!/usr/bin/env python3
"""从 prodb 生成「项目全景」（项目 + 子系统两层）。

产物：
  docs/项目全景.html        可搜、按类分组、项目可展开子系统
  docs/项目全景清单.md      分组表格，项目下缩进列子系统

用法: python tools/build_overview.py
"""
import json
import os
import sqlite3
import sys

sys.stdout.reconfigure(encoding='utf-8', errors='replace')

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DB = os.environ.get('PRODB_DB', os.path.join(ROOT, 'data', 'prodb.db')).replace('\\', '/')
DOCS = os.path.join(ROOT, 'docs')
os.makedirs(DOCS, exist_ok=True)

KIND_CN = {'game': '游戏', 'tool': '工具', 'engine': '引擎', 'web': 'Web', 'datapack': '数据包',
           'decompiled': '反编译产物', 'doc': '文档', 'lib': '库', 'other': '其他'}
ORDER = ['game', 'tool', 'engine', 'web', 'datapack', 'lib', 'doc', 'decompiled', 'other']
ROLE_CN = {'src': '源码', 'test': '测试', 'tool': '工具', 'editor': '编辑器', 'docs': '文档',
           'asset': '资源', 'build': '构建', 'vendor': '第三方'}


def load():
    con = sqlite3.connect(DB, timeout=15)
    con.row_factory = sqlite3.Row
    rows = con.execute("""
      SELECT p.id,p.name,p.path,p.kind,p.purpose,p.lang,p.loc,p.file_count,
             (SELECT b.name FROM project b WHERE b.id=p.is_backup_of) AS backup_of_name
      FROM project p WHERE p.status!='deleted' ORDER BY
        CASE p.kind WHEN 'game' THEN 1 WHEN 'tool' THEN 2 WHEN 'engine' THEN 3 WHEN 'web' THEN 4
                    WHEN 'datapack' THEN 5 WHEN 'lib' THEN 6 WHEN 'doc' THEN 7
                    WHEN 'decompiled' THEN 8 ELSE 9 END, p.loc DESC""").fetchall()
    projs = []
    for r in rows:
        d = dict(r)
        d['keywords'] = [x[0] for x in con.execute(
            "SELECT term FROM keyword WHERE project_id=? ORDER BY weight DESC, term LIMIT 10", (r['id'],))]
        d['modules'] = [dict(x) for x in con.execute(
            "SELECT rel_path, role, summary, loc FROM module WHERE project_id=? ORDER BY loc DESC",
            (r['id'],))]
        projs.append(d)
    con.close()
    return projs


def build_md(projs):
    tl = sum(p['loc'] for p in projs)
    tf = sum(p['file_count'] for p in projs)
    nm = sum(len(p['modules']) for p in projs)
    L = [f'# 项目全景清单\n',
         f'共 **{len(projs)}** 个项目 · **{nm}** 个成体系模块 · **{tl:,}** 行 · **{tf:,}** 个文件  ',
         '来源：`prodb` → `<repo>/data/prodb.db`\n']
    for k in ORDER:
        g = [p for p in projs if p['kind'] == k]
        if not g:
            continue
        L.append(f'\n## {KIND_CN[k]}（{len(g)}）\n')
        for p in g:
            bk = f'（{p["backup_of_name"]} 的备份）' if p['backup_of_name'] else ''
            loc = f'{p["loc"]:,}' + ('⁴' if p['kind'] == 'decompiled' else '')
            L.append(f'### {p["name"]}  <sub>{p["lang"] or "—"} · {loc} 行 · {p["file_count"]:,} 文件</sub>\n')
            L.append(f'{bk}{p["purpose"] or "(无定位)"}\n')
            L.append(f'`{p["path"]}`\n')
            if p['modules']:
                L.append('| 子系统 | 说明 | 路径 | 行数 |')
                L.append('|---|---|---|---|')
                for m in p['modules']:
                    role = ROLE_CN.get(m['role'], m['role'] or '')
                    sm = (m['summary'] or '').replace('|', r'\|')
                    L.append(f'| {role} | {sm} | `{m["rel_path"]}` | {m["loc"]:,} |')
                L.append('')
    L.append('\n⁴ 反编译产物按前 4000 文件统计。')
    path = os.path.join(DOCS, '项目全景清单.md')
    open(path, 'w', encoding='utf-8').write('\n'.join(L))
    return path


TPL = '''<!DOCTYPE html>
<html lang="zh-CN"><head><meta charset="utf-8"><style>
.pdb{color:var(--foreground);font-size:13px;line-height:1.5}
.pdb h1{font-size:17px;margin:0 0 4px;font-weight:600}
.pdb .stats{color:var(--muted-foreground);font-size:12px;margin-bottom:10px}
.pdb .stats b{color:var(--foreground);font-weight:600}
.pdb input{width:100%;box-sizing:border-box;padding:7px 10px;font-size:13px;color:var(--foreground);
 background:transparent;border:1px solid var(--border);border-radius:6px;outline:none;font-family:inherit}
.pdb input:focus{border-color:var(--accent)}
.pdb .hint{color:var(--muted-foreground);font-size:11px;margin:6px 0 8px}
.pdb .list{max-height:900px;overflow-y:auto;padding-right:6px}
.pdb .grp{margin:14px 0 6px;font-size:11px;letter-spacing:.08em;color:var(--muted-foreground)}
.pdb .grp b{color:var(--accent);font-weight:600}
.pdb .card{border-left:2px solid var(--border);padding:7px 0 7px 10px;margin-bottom:8px}
.pdb .card:hover{border-left-color:var(--accent)}
.pdb .hd{display:flex;align-items:baseline;gap:8px;flex-wrap:wrap;cursor:pointer}
.pdb .nm{font-weight:600;font-size:13.5px}
.pdb .badge{font-size:10.5px;color:var(--accent);border:1px solid var(--border);border-radius:3px;padding:0 5px;line-height:15px}
.pdb .bk{font-size:10.5px;color:var(--muted-foreground);font-style:italic}
.pdb .meta{margin-left:auto;font-size:11px;color:var(--muted-foreground);font-variant-numeric:tabular-nums}
.pdb .pp{opacity:.92;margin-top:2px}
.pdb .pa{font-family:ui-monospace,Consolas,monospace;font-size:11px;color:var(--muted-foreground);margin-top:2px;word-break:break-all}
.pdb .kw{margin-top:4px;display:flex;gap:4px;flex-wrap:wrap}
.pdb .kw span{font-size:10.5px;color:var(--muted-foreground);border:1px solid var(--border);border-radius:9px;padding:0 6px;line-height:15px}
.pdb .mods{margin-top:6px;display:none}
.pdb .card.open .mods{display:block}
.pdb .mod{display:flex;gap:8px;padding:2px 0 2px 8px;border-left:1px solid var(--border);font-size:12px}
.pdb .mod .rl{font-size:10px;color:var(--muted-foreground);min-width:26px}
.pdb .mod .sm{flex:1}
.pdb .mod .pt{font-family:ui-monospace,Consolas,monospace;font-size:10.5px;color:var(--muted-foreground)}
.pdb .mod .lc{font-size:10.5px;color:var(--muted-foreground);font-variant-numeric:tabular-nums}
.pdb .tg{font-size:10.5px;color:var(--muted-foreground);cursor:pointer;user-select:none}
.pdb .none{color:var(--muted-foreground);padding:20px 0}
</style></head><body><div class="pdb">
<h1>项目全景</h1>
<div class="stats"><b>__N__</b> 个项目 · <b>__M__</b> 个子系统 · <b>__LOC__</b> 行 · <b>__FILES__</b> 个文件</div>
<input id="q" placeholder="搜项目 / 子系统 / 路径 / 关键词…  例：战斗系统、抓包、NavMesh、水印">
<div class="hint">点项目行展开子系统 · 双击项目名让 AI 打开完整卡片</div>
<div class="list" id="list"></div>
</div><script>
const P=__DATA__;
const KIND={game:'游戏',tool:'工具',engine:'引擎',web:'Web',datapack:'数据包',decompiled:'反编译',doc:'文档',lib:'库',other:'其他'};
const ROLE={src:'源码',test:'测试',tool:'工具',editor:'编辑器',docs:'文档',asset:'资源',build:'构建'};
const ORDER=['game','tool','engine','web','datapack','lib','doc','decompiled','other'];
const q=document.getElementById('q'),list=document.getElementById('list');
const esc=s=>(s==null?'':String(s)).replace(/[<>&]/g,c=>({'<':'&lt;','>':'&gt;','&':'&amp;'}[c]));
function match(p,t){return !t||(p.name+' '+p.path+' '+(p.purpose||'')+' '+p.keywords.join(' ')+' '
  +p.modules.map(m=>(m.summary||'')+' '+m.rel_path).join(' ')).toLowerCase().includes(t);}
function render(term,openAll){
  const t=term.trim().toLowerCase();
  const hit=P.filter(p=>match(p,t));
  if(!hit.length){list.innerHTML='<div class="none">没有匹配「'+esc(term)+'」</div>';return;}
  let h='';
  for(const k of ORDER){
    const g=hit.filter(p=>p.kind===k); if(!g.length) continue;
    h+='<div class="grp">'+KIND[k]+' <b>'+g.length+'</b></div>';
    for(const p of g){
      const ms=p.modules;
      h+='<div class="card'+(openAll?' open':'')+'" data-ref="'+esc(p.name)+'"><div class="hd"><span class="nm">'+esc(p.name)+'</span>'
       +'<span class="badge">'+KIND[p.kind]+'</span>'
       +(p.backup_of_name?'<span class="bk">← '+esc(p.backup_of_name)+' 的备份</span>':'')
       +'<span class="meta">'+(p.loc||0).toLocaleString()+' 行 · '+esc(p.lang||'—')+' · '+(p.file_count||0).toLocaleString()+' 文件 · '+ms.length+' 子系统</span></div>'
       +'<div class="pp">'+esc(p.purpose||'(无定位)')+'</div>'
       +'<div class="pa">'+esc(p.path)+'</div>'
       +(p.keywords.length?'<div class="kw">'+p.keywords.slice(0,8).map(x=>'<span>'+esc(x)+'</span>').join('')+'</div>':'')
       +(ms.length?'<div class="tg">▸ '+ms.length+' 个子系统</div>':'')
       +'<div class="mods">'+ms.map(m=>'<div class="mod"><span class="rl">'+(ROLE[m.role]||m.role||'')+'</span>'
          +'<span class="sm">'+esc(m.summary||'(无说明)')+'</span>'
          +'<span class="pt">'+esc(m.rel_path)+'</span>'
          +'<span class="lc">'+(m.loc||0).toLocaleString()+'</span></div>').join('')+'</div>'
       +'</div>';
    }
  }
  list.innerHTML=h;
  list.querySelectorAll('.card').forEach(el=>{
    const hd=el.querySelector('.hd');
    hd.onclick=()=>el.classList.toggle('open');
    hd.ondblclick=()=>{const r=el.dataset.ref;
      if(window.hermes&&window.hermes.send){el.classList.add('open');
        window.hermes.send('用 prodb 给我看 '+r+' 的完整卡片和所有子系统（怎么用、核心逻辑、坑）');}};
  });
}
q.oninput=()=>render(q.value, q.value.trim().length>0);
render('',false);
</script></body></html>'''


def build_html(projs):
    tl = sum(p['loc'] for p in projs)
    tf = sum(p['file_count'] for p in projs)
    nm = sum(len(p['modules']) for p in projs)
    data = [{k: p[k] for k in ('name', 'path', 'kind', 'purpose', 'lang', 'loc', 'file_count',
                               'backup_of_name', 'keywords', 'modules')} for p in projs]
    out = (TPL.replace('__N__', str(len(projs))).replace('__M__', str(nm))
              .replace('__LOC__', f'{tl:,}').replace('__FILES__', f'{tf:,}')
              .replace('__DATA__', json.dumps(data, ensure_ascii=False)))
    path = os.path.join(DOCS, '项目全景.html')
    open(path, 'w', encoding='utf-8').write(out)
    return path, len(projs), nm, tl, tf


if __name__ == '__main__':
    projs = load()
    md = build_md(projs)
    html, n, nm, tl, tf = build_html(projs)
    print(f'{n} 项目 / {nm} 子系统 / {tl:,} 行 / {tf:,} 文件')
    print('MD  ->', md)
    print('HTML->', html)
    no_mod = [p['name'] for p in projs if not p['modules']]
    if no_mod:
        print(f'{len(no_mod)} 个项目还没有子系统：', ', '.join(no_mod[:12]))
