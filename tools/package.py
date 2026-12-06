#!/usr/bin/env python3
"""打发布小包：可执行文件 + schema + 文档，平台无关（只用标准库）。

  python tools/package.py --exe build/prodb.exe --platform win64
  python tools/package.py --exe build/prodb     --platform linux-x86_64 --out dist

产物：dist/prodb-<VERSION>-<platform>.zip，并打印 sha256。
包里绝不含数据库：exe 首次运行自己 `init` 出空库。
"""
from __future__ import annotations

import argparse
import hashlib
import os
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VERSION = (ROOT / "VERSION").read_text(encoding="utf-8").strip() or "0.0.0"

USAGE = """prodb {ver} ({plat}, 单文件可执行，无需额外依赖)

解压后在当前目录执行：

  {exe} init                              建空库 ./data/prodb.db（schema + FTS 就绪）
  {exe} scan <你的项目目录> --apply         扫目录建卡片（Unity 认 Assets+ProjectSettings）
  {exe} add  <某个项目> --purpose "一句话"   单个入库
  {exe} find 寻路                          中文检索（2 字词可用）
  {exe} get  <项目名>                      完整卡片
  {exe} sym  ConfigManager                 符号 -> 文件:行
  {exe} doctor                            一致性检查（自动修 FTS）

库位置用 PRODB_DB 环境变量改，默认 ./data/prodb.db。
空库是正常起点：0 个项目，schema 齐全，随时可扫。

许可 MIT，见 LICENSE；SQLite 3.54.1 公有领域，见 THIRD-PARTY-NOTICES.md。
"""

PLATFORMS = {
    "win64": "prodb.exe",
    "linux-x86_64": "prodb",
    "macos-arm64": "prodb",
    "macos-x86_64": "prodb",
}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True, help="编译产物路径")
    ap.add_argument("--platform", required=True, choices=sorted(PLATFORMS))
    ap.add_argument("--out", default=str(ROOT / "dist"))
    ap.add_argument("--version", default=VERSION)
    a = ap.parse_args()

    exe = Path(a.exe)
    if not exe.is_file():
        print(f"[ERR] 找不到可执行文件：{exe}", file=sys.stderr)
        return 2

    name = f"prodb-{a.version}-{a.platform}"
    top = name
    out_dir = Path(a.out)
    out_dir.mkdir(parents=True, exist_ok=True)
    zip_path = out_dir / f"{name}.zip"

    def add(z: zipfile.ZipFile, src: Path, arc: str) -> None:
        if not src.exists():
            print(f"[warn] 缺文件，跳过：{src}", file=sys.stderr)
            return
        z.write(src, f"{top}/{arc}")

    with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        z.write(exe, f"{top}/{PLATFORMS[a.platform]}")          # 统一改名
        add(z, ROOT / "schema" / "schema.sql", "schema/schema.sql")
        add(z, ROOT / "schema" / "resource.sql", "schema/resource.sql")
        add(z, ROOT / "config.json", "config.json")
        add(z, ROOT / "README.md", "README.md")
        add(z, ROOT / "LICENSE", "LICENSE")
        add(z, ROOT / "THIRD-PARTY-NOTICES.md", "THIRD-PARTY-NOTICES.md")
        z.writestr(f"{top}/USAGE.txt",
                   USAGE.format(ver=a.version, plat=a.platform, exe=PLATFORMS[a.platform]))

    raw = zip_path.read_bytes()
    print(f"{zip_path}  {len(raw)/1048576:.2f} MB  files={len(zipfile.ZipFile(zip_path).namelist())}")
    print(f"sha256  {hashlib.sha256(raw).hexdigest()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
