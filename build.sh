#!/bin/bash
# projdb 一条命令：源码 -> 可执行文件 + 空数据库
#   ./build.sh              默认建到 ./data/projdb.db（已存在则只补 schema，不覆盖数据）
#   PROJDB_DB=/path ./build.sh   指定库位置
set -e
cd "$(dirname "$0")"
mkdir -p build data

# MSYS 下 $(pwd) 是 /f/...，原生 exe 只认 F:/...；pwd -W 给 Windows 形式
HERE="$(pwd -W 2>/dev/null || pwd)"
DB="${PROJDB_DB:-$HERE/data/projdb.db}"
export PROJDB_DB="$DB"

# 平台差异：Windows 要求 .exe 后缀与静态链接；Linux/macOS 不需要
EXE=""
STDLINK="-static -static-libgcc -static-libstdc++"
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) EXE=".exe" ;;
  Darwin) STDLINK="" ;;
esac

# MSYS 下常常没有 cc 这个别名，$CC 也可能是外部环境塞进来的死路径：验证能跑再认
CC="${CC:-gcc}"
command -v "$CC" >/dev/null 2>&1 || CC=gcc
command -v "$CC" >/dev/null 2>&1 || CC=clang

SQLITE_FLAGS="-O2 -std=c11 -w -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_RTREE -DSQLITE_THREADSAFE=1 \
-DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1 -DSQLITE_OMIT_DEPRECATED"

if [ ! -f build/sqlite3.o ] || [ vendor/sqlite3.c -nt build/sqlite3.o ]; then
  echo "[1/3] compiling sqlite3.c amalgamation ..."
  $CC $SQLITE_FLAGS -c vendor/sqlite3.c -o build/sqlite3.o
else
  echo "[1/3] sqlite3.o up to date"
fi

if [ ! -f build/libminiz.a ]; then
  echo "[2/4] compiling miniz ..."
  mkdir -p build/mz
  "$CC" -O2 -w -Ivendor -c vendor/miniz.c      -o build/mz/miniz.o
  "$CC" -O2 -w -Ivendor -c vendor/miniz_tdef.c  -o build/mz/miniz_tdef.o
  "$CC" -O2 -w -Ivendor -c vendor/miniz_tinfl.c -o build/mz/miniz_tinfl.o
  "$CC" -O2 -w -Ivendor -c vendor/miniz_zip.c   -o build/mz/miniz_zip.o
  ar rcs build/libminiz.a build/mz/miniz.o build/mz/miniz_tdef.o build/mz/miniz_tinfl.o build/mz/miniz_zip.o
else
  echo "[2/4] miniz up to date"
fi

echo "[3/4] compiling projdb ..."
g++ -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
    -Isrc -Ivendor \
    src/common.cpp src/json.cpp src/textproc.cpp src/scanner.cpp src/db.cpp src/ai.cpp \
    src/cmd_ai.cpp src/hub_core.cpp src/hub_cmd.cpp src/vol_build.cpp src/vol_store.cpp src/vol_cmd.cpp src/vol_mft.cpp src/short_cmd.cpp src/proj_refresh.cpp src/mcp_vol.cpp src/main.cpp \
    build/sqlite3.o build/libminiz.a -o "build/projdb$EXE" \
    $STDLINK -lpthread

echo "[4/4] ok -> $(ls -lh "build/projdb$EXE" | awk '{print $5}') build/projdb$EXE"

# ③ 建空库（幂等）：不动已有数据，只确保 schema 与 FTS 就绪
if [ -f "$DB" ]; then
  echo "[db] 已存在，校验 schema：$DB"
else
  echo "[db] 新建空库：$DB"
fi
"build/projdb$EXE" init
"build/projdb$EXE" doctor | sed 's/^/     /'

cat <<EOF

完成。接下来：
  ./build/projdb${EXE} scan <你的项目根> --apply     # 扫目录建卡片
  ./build/projdb${EXE} add  <某个项目> --purpose "..."  # 单个入库
  ./build/projdb${EXE} find 寻路 --json              # 中文检索
空库是正常起点：项目 0 条，schema 齐全，随时可扫。
EOF
