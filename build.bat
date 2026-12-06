@echo off
setlocal
chcp 65001 >nul
cd /d "%~dp0"

set MSVC=C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Tools\MSVC\14.44.35207
set SDK=C:\Program Files (x86)\Windows Kits\10
set SDKV=10.0.26100.0
set INCLUDE=%MSVC%\include;%SDK%\Include\%SDKV%\ucrt;%SDK%\Include\%SDKV%\shared;%SDK%\Include\%SDKV%\um
set LIB=%MSVC%\lib\x64;%SDK%\Lib\%SDKV%\ucrt\x64;%SDK%\Lib\%SDKV%\um\x64
set PATH=%MSVC%\bin\Hostx64\x64;%PATH%

if not exist build mkdir build

echo [1/4] sqlite3.c ...
cl /nologo /utf-8 /TC /O2 /w /DSQLITE_ENABLE_FTS5 /DSQLITE_ENABLE_RTREE /DSQLITE_THREADSAFE=1 /DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1 /DSQLITE_OMIT_DEPRECATED /Ivendor /c vendor\sqlite3.c /Fobuild\sqlite3.obj
if errorlevel 1 exit /b 1

echo [2/4] miniz ...
cl /nologo /utf-8 /TC /O2 /w /Ivendor /c vendor\miniz.c       /Fobuild\mz_miniz.obj
cl /nologo /utf-8 /TC /O2 /w /Ivendor /c vendor\miniz_tdef.c   /Fobuild\mz_tdef.obj
cl /nologo /utf-8 /TC /O2 /w /Ivendor /c vendor\miniz_tinfl.c  /Fobuild\mz_tinfl.obj
cl /nologo /utf-8 /TC /O2 /w /Ivendor /c vendor\miniz_zip.c    /Fobuild\mz_zip.obj
if errorlevel 1 exit /b 1

echo [3/4] prodb + hub ...
for %%f in (common json textproc scanner db ai cmd_ai hub_core hub_cmd main) do (
  cl /nologo /utf-8 /EHsc /std:c++20 /O2 /Isrc /Ivendor /c src\%%f.cpp /Fobuild\%%f.obj
  if errorlevel 1 exit /b 1
)
cl /nologo /EHsc /Febuild\prodb.exe ^
   build\common.obj build\json.obj build\textproc.obj build\scanner.obj build\db.obj ^
   build\ai.obj build\cmd_ai.obj build\hub_core.obj build\hub_cmd.obj build\main.obj ^
   build\sqlite3.obj build\mz_miniz.obj build\mz_tdef.obj build\mz_tinfl.obj build\mz_zip.obj ^
   shell32.lib
if errorlevel 1 exit /b 1

echo [4/4] done -^> build\prodb.exe
