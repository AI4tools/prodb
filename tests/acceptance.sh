#!/bin/bash
# prodb 验收脚本：干净库 → 建库 → 断言检索/中文/去重/CLI JSON
# 用法: bash tests/acceptance.sh        （不依赖本机任何真实项目目录，自己造三个假工程）
cd "$(dirname "$0")/.." || exit 1
# 可执行文件按平台取（Windows 编译出 prodb.exe，Linux/macOS 是 prodb）
if [ -n "$PRODB_EXE" ] && [ -x "$PRODB_EXE" ]; then P="$PRODB_EXE"
elif [ -x ./build/prodb ]; then P=./build/prodb
elif [ -x ./build/prodb.exe ]; then P=./build/prodb.exe
else echo "先跑 ./build.sh 生成 build/prodb[.exe]"; exit 1; fi

FIXWIN="$(pwd -W 2>/dev/null || pwd)"      # 原生 exe 只认 F:/... 形式，不认 /f/...
FIX="$FIXWIN/build/_accept_fix.$$"       # 放仓库内，跑完删掉
export PRODB_DB="$FIXWIN/data/_accept.db"
rm -f "$PRODB_DB" "$PRODB_DB-wal" "$PRODB_DB-shm"
rm -rf "$FIX"; mkdir -p "$FIX"

pass=0; fail=0
chk() { # name got want
  if [ "$2" = "$3" ]; then printf '  PASS  %-40s %s\n' "$1" "$2"; pass=$((pass+1))
  else printf '  FAIL  %-40s got=[%s] want=[%s]\n' "$1" "$2" "$3"; fail=$((fail+1)); fi
}
PY="$(command -v python3 || command -v python || echo python3)"
jq_() { "$PY" -c "import sys,json;d=json.load(sys.stdin);print(eval('d'+sys.argv[1]))" "$1"; }

# ── 夹具：三个不同工程结构的假项目 ──
A1="$FIX/maaproject"                  # cpp：CMakeLists + src
mkdir -p "$A1/src"
printf 'cmake_minimum_required(VERSION 3.20)\nproject(maa CXX)\n' > "$A1/CMakeLists.txt"
printf '#include <cstdio>\nint main(){return 0;}\n' > "$A1/src/main.cpp"
A2="$FIX/game/FPSGame"                # unity：Assets + ProjectSettings
mkdir -p "$A2/Assets/Scripts" "$A2/ProjectSettings"
printf 'class Gun {}\n' > "$A2/Assets/Scripts/Gun.cs"
printf 'm_EditorVersion: 2022.3.0f1\n' > "$A2/ProjectSettings/ProjectVersion.txt"
A3="$FIX/gameProject/jxgy2"           # unity：Assets/Scripts/UI
mkdir -p "$A3/Assets/Scripts/UI"
printf 'class MainUI {}\n' > "$A3/Assets/Scripts/UI/MainUI.cs"

echo "── 1. init ──"
$P init >/dev/null 2>&1
chk "init 建表数（13 业务表 + 7 个 FTS 影子表）" "$($P init --json | jq_ "['tables'].__len__()")" "20"

echo "── 2. add（含扫描）──"
$P add "$A1" --purpose "自动化编排与反编译分析主战场" \
   --tag "maa,自动化" --alias "maa" --keywords "明日方舟,自动化,反编译" >/dev/null
$P add "$A2" --purpose "Unity 第一人称射击游戏，含武器系统与 NavMesh 寻路" \
   --tag "unity,fps" --keywords "武器系统,NavMesh,寻路" >/dev/null
$P add "$A3" --purpose "剑侠情缘2 界面还原与 UI 走查" \
   --tag "ui,还原" --keywords "界面还原,截图对比,UI走查" >/dev/null
chk "入库项目数" "$($P ls --json | jq_ "['count']")" "3"
chk "FTS 行数"   "$($P doctor --json | jq_ "['fts_rows']")" "3"

echo "── 3. 中文检索断言 ──"
chk "find 截图 → jxgy2"        "$($P find 截图 --json | jq_ "['hits'][0]['name']")" "jxgy2"
chk "find 截图 via"            "$($P find 截图 --json | jq_ "['hits'][0]['via']")"  "fts"
chk "find 寻路 → FPSGame"      "$($P find 寻路 --json | jq_ "['hits'][0]['name']")" "FPSGame"
chk "find 武器(2字) → FPSGame" "$($P find 武器 --json | jq_ "['hits'][0]['name']")" "FPSGame"
chk "find 界面还原 → jxgy2"    "$($P find 界面还原 --json | jq_ "['hits'][0]['name']")" "jxgy2"
chk "find 单字 剑 → LIKE兜底"  "$($P find 剑 --json | jq_ "['hits'][0]['via']")" "like"
chk "find MAA 英文"            "$($P find MAA --json | jq_ "['hits'][0]['name']")" "maaproject"
chk "find 不存在 → 0"          "$($P find 量子纠缠 --json | jq_ "['count']")" "0"

echo "── 4. 增删改 ──"
$P set jxgy2 --purpose "改过的定位" >/dev/null
chk "set 生效"                 "$($P get jxgy2 --json | jq_ "['purpose']")" "改过的定位"
$P tag add jxgy2 "新标签" >/dev/null
chk "tag add 生效"             "$($P get jxgy2 --json | jq_ "['tags'].__len__()")" "3"
$P kw add jxgy2 "临时关键词" >/dev/null
chk "kw add 生效"              "$($P kw ls jxgy2 --json | jq_ "['keywords'].__len__()")" "4"
$P rm jxgy2 >/dev/null
chk "软删后 find 不返回"        "$($P find 截图 --json | jq_ "['count']")" "0"
chk "软删后 ls 不显示"          "$($P ls --json | jq_ "['count']")" "2"
$P add "$A3" --no-scan --purpose "界面还原" --keywords "截图对比" >/dev/null
$P sql "UPDATE project SET status='active' WHERE name='jxgy2'" >/dev/null
$P reindex >/dev/null
chk "恢复后 find 截图 命中"     "$($P find 截图 --json | jq_ "['count']")" "1"

echo "── 5. 一致性 ──"
chk "doctor missing_fts"       "$($P doctor --json | jq_ "['missing_fts']")" "0"
chk "doctor healthy"           "$($P doctor --json | jq_ "['healthy']")" "True"

echo "── 6. CLI JSON 输出 ──"
OUT=$($P find "截图" --json 2>/dev/null)
chk "CLI JSON ok"              "$(echo "$OUT" | "$PY" -c "import sys,json;print(json.load(sys.stdin)['ok'])")" "True"
chk "CLI JSON find 命中"       "$(echo "$OUT" | "$PY" -c "import sys,json;print('jxgy2' in str(json.load(sys.stdin)))")" "True"

echo
echo "════════ PASS=$pass FAIL=$fail ════════"
rm -f "$PRODB_DB" "$PRODB_DB-wal" "$PRODB_DB-shm"
rm -rf "$FIX"
[ "$fail" -eq 0 ]
