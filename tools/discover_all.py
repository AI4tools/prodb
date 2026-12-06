#!/usr/bin/env python3
"""按「项目类型」递归发现所有整体项目（Unity / 网站 / .NET / C++ / Python / 数据包）。

与旧 discover 的区别：旧逻辑只认 README/AGENTS/.git 这类"标记文件"，
会漏掉大量真项目；这里认的是**工程结构本身**。

用法：
  python tools/discover_all.py --dry                 # 只看找到什么
  python tools/discover_all.py --dry --root . --root ../other-root
  PRODB_ROOTS="D:/work,E:/assets" python tools/discover_all.py --dry    # 或用环境变量给根
"""
import json
import sqlite3
import os
import sys

sys.stdout.reconfigure(encoding='utf-8', errors='replace')

# 扫描根：命令行 --root 优先，其次 PRODB_ROOTS（逗号分隔），最后退回当前目录
ROOTS = [r.strip() for r in os.environ.get("PRODB_ROOTS", ".").split(",") if r.strip()]
_HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DB = os.environ.get("PRODB_DB", os.path.join(_HERE, "data", "prodb.db")).replace("\\", "/")
MAX_DEPTH = 5
SKIP = {'.git', 'node_modules', 'Library', 'obj', 'bin', 'Build', 'Builds', 'Temp', 'Logs',
        '.venv', 'venv', '__pycache__', '.next', 'dist', 'target', '.idea', '.vs', 'packages',
        '.cache', '.gradle', 'Intermediate', 'DerivedDataCache', 'StreamingAssets', '.trae',
        '.vscode', '.claude', '.opencode', 'nupkg', 'blob_storage', 'Cache', 'CachedData',
        'CachedExtensionVSIXs', 'CachedConfigurations', 'Backups', 'GPUCache', 'Code Cache',
        'DawnCache', 'GrShaderCache', 'ShaderCache', 'Crashpad', 'Network', 'Partitions'}
# 这些内部目录一旦命中就不再下钻（避免把依赖/构建产物当项目）
HARD_STOP = {'node_modules', 'Library', 'obj', 'bin', 'Build', 'Builds', 'Temp', 'Logs',
             '.git', '.venv', 'venv', '__pycache__', 'dist', 'target', '.next', 'packages',
             'Intermediate', 'DerivedDataCache', 'nupkg'}


def has(d, name):
    return os.path.exists(os.path.join(d, name))


def any_glob(d, suffix):
    try:
        return any(f.lower().endswith(suffix) for f in os.listdir(d) if os.path.isfile(os.path.join(d, f)))
    except Exception:
        return False


def classify(d):
    """返回 (类型, 证据) 或 (None, None)。只认工程结构，不认 README。"""
    # Unity：Assets + ProjectSettings 同层
    if has(d, 'Assets') and (has(d, 'ProjectSettings') or has(d, 'ProjectSettings/ProjectVersion.txt')):
        return 'unity', 'Assets + ProjectSettings'
    # Minecraft 数据包
    if has(d, 'pack.mcmeta'):
        return 'datapack', 'pack.mcmeta'
    # .NET 解决方案
    if any_glob(d, '.sln') or any_glob(d, '.csproj') or any_glob(d, '.fsproj'):
        return 'dotnet', '*.sln / *.csproj'
    # Web：根 package.json（非 UI 框架子目录）
    if has(d, 'package.json') and not has(d, 'Assets'):
        try:
            pj = json.load(open(os.path.join(d, 'package.json'), encoding='utf-8', errors='replace'))
        except Exception:
            pj = {}
        deps = {**(pj.get('dependencies') or {}), **(pj.get('devDependencies') or {})}
        webish = any(k in deps for k in ('react', 'vue', 'svelte', 'next', 'nuxt', 'vite',
                                         'webpack', 'astro', 'express', 'koa', 'fastify')) \
                 or has(d, 'index.html') or has(d, 'vite.config.ts') or has(d, 'vite.config.js')
        if webish:
            return 'web', 'package.json + 前端/服务端依赖'
        return 'node', 'package.json'
    # C/C++ 工程
    if has(d, 'CMakeLists.txt') or has(d, 'meson.build') or has(d, 'Makefile'):
        if has(d, 'src') or has(d, 'source') or has(d, 'include') or any_glob(d, '.cpp'):
            return 'cpp', 'CMakeLists/Makefile + 源码目录'
    # Python 工程
    if has(d, 'pyproject.toml') or has(d, 'setup.py') or has(d, 'requirements.txt'):
        if has(d, 'src') or any_glob(d, '.py'):
            return 'python', 'pyproject/setup/requirements + *.py'
    # Rust / Go
    if has(d, 'Cargo.toml'):
        return 'rust', 'Cargo.toml'
    if has(d, 'go.mod'):
        return 'go', 'go.mod'
    # Gradle / Java
    if has(d, 'build.gradle') or has(d, 'build.gradle.kts') or has(d, 'pom.xml'):
        return 'java', 'build.gradle / pom.xml'
    return None, None


def known_projects():
    """库内已有项目的路径集合——它们是项目边界，扫到时不再深入。"""
    try:
        con = sqlite3.connect(DB, timeout=10)
        rows = {r[0].replace('\\', '/').rstrip('/') for r in
                con.execute("SELECT path FROM project WHERE status!='deleted'")}
        con.close()
        return rows
    except Exception:
        return set()


KNOWN = set()
VENDOR_HINT = ('/eigen3/', '/third_party/', '/3rdparty/', '/vendor/', '/external/', '/extern/',
               '/deps/', '/node_modules/', '/.venv/', '/venv/')


def walk(root, out, depth=0):
    rp = root.replace('\\', '/').rstrip('/')
    if rp in KNOWN:                      # 已知项目边界：记下，不深入
        out.append({'path': rp, 'kind': 'known', 'evidence': '已入库', 'depth': depth})
        return
    if depth > MAX_DEPTH:
        return
    low = rp.lower() + '/'
    if 'decompilation' in low or 'jenkins' in low:
        return
    if any(v in low for v in VENDOR_HINT):
        return
    try:
        entries = sorted(os.listdir(root))
    except Exception:
        return
    kind, ev = classify(root)
    if kind:
        out.append({'path': root.replace('\\', '/'), 'kind': kind, 'evidence': ev, 'depth': depth})
        return                      # 项目边界：不再往里找子项目
    for name in entries:
        p = os.path.join(root, name)
        if not os.path.isdir(p):
            continue
        if name in HARD_STOP or name.startswith('.'):
            continue
        walk(p, out, depth + 1)


def main():
    argv = sys.argv[1:]
    roots = []
    for i, a in enumerate(argv):
        if a == '--root' and i + 1 < len(argv):
            roots.append(argv[i + 1].replace('\\', '/'))
    if not roots:
        roots = ROOTS
    global KNOWN
    KNOWN = known_projects()
    out = []
    for r in roots:
        if os.path.isdir(r):
            before = len(out)
            walk(r, out)
            print(f'{r}: +{len(out)-before} 个项目')
    by_kind = {}
    for p in out:
        by_kind.setdefault(p['kind'], []).append(p)
    print(f'\n合计 {len(out)} 个项目，{len(by_kind)} 种类型')
    for k, v in sorted(by_kind.items(), key=lambda x: -len(x[1])):
        print(f'  {k:10} {len(v):3}')
    print()
    for k, v in sorted(by_kind.items()):
        print(f'--- {k} ({len(v)}) ---')
        for p in v:
            print(f'  {p["path"]}')
    open(os.path.join(_HERE, 'docs', 'discovered_all.json'), 'w', encoding='utf-8').write(
        json.dumps(out, ensure_ascii=False, indent=1))
    print('\n-> docs/discovered_all.json')


if __name__ == '__main__':
    main()
