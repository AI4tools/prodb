# projdb -- one command: source -> binary + empty database
#   make            编译 + 建空库 ./data/projdb.db
#   make test       端到端验收（自造假工程，不依赖本机数据）
#   make gate       发布前隐私闸门
#   make clean      删产物（不动 data/）

CXX      ?= g++
CC       ?= gcc
# MSYS 下 $(CURDIR) 是 /f/...，原生 exe 只认 F:/...；优先用 pwd -W
PWDW     := $(shell pwd -W 2>/dev/null || pwd)
DB       ?= $(PWDW)/data/projdb.db
UNAME_S  := $(shell uname -s)

ifeq ($(OS),Windows_NT)
  EXE := .exe
else ifneq (,$(filter MINGW% MSYS% CYGWIN%,$(UNAME_S)))
  EXE := .exe
else
  EXE :=
endif

# -static 在 macOS 上不成立
ifeq ($(UNAME_S),Darwin)
  LDFLAGS_STATIC :=
else
  LDFLAGS_STATIC := -static -static-libgcc -static-libstdc++
endif

SQLITE_FLAGS := -O2 -std=c11 -w -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_RTREE \
                -DSQLITE_THREADSAFE=1 -DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1 -DSQLITE_OMIT_DEPRECATED
CXXFLAGS     := -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter \
                -Wno-missing-field-initializers -Isrc -Ivendor

SRC := src/common.cpp src/json.cpp src/textproc.cpp src/scanner.cpp src/db.cpp \
       src/ai.cpp src/cmd_ai.cpp src/hub_core.cpp src/hub_cmd.cpp src/vol_build.cpp src/vol_store.cpp src/vol_cmd.cpp src/vol_mft.cpp src/short_cmd.cpp src/proj_refresh.cpp src/mcp_vol.cpp src/main.cpp
CSRC := vendor/miniz.c vendor/miniz_tdef.c vendor/miniz_tinfl.c vendor/miniz_zip.c
HDR := $(wildcard src/*.hpp)

.PHONY: all db test gate clean
all: db

build/sqlite3.o: vendor/sqlite3.c
	@mkdir -p build
	$(CC) $(SQLITE_FLAGS) -c $< -o $@

build/libminiz.a: $(CSRC) vendor/miniz.h vendor/miniz_common.h vendor/miniz_zip.h
	@mkdir -p build/mz
	$(CC) -O2 -w -Ivendor -c vendor/miniz.c      -o build/mz/miniz.o
	$(CC) -O2 -w -Ivendor -c vendor/miniz_tdef.c  -o build/mz/miniz_tdef.o
	$(CC) -O2 -w -Ivendor -c vendor/miniz_tinfl.c -o build/mz/miniz_tinfl.o
	$(CC) -O2 -w -Ivendor -c vendor/miniz_zip.c   -o build/mz/miniz_zip.o
	$(AR) rcs $@ build/mz/miniz.o build/mz/miniz_tdef.o build/mz/miniz_tinfl.o build/mz/miniz_zip.o

build/projdb$(EXE): $(SRC) $(HDR) build/sqlite3.o build/libminiz.a
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(SRC) build/sqlite3.o build/libminiz.a -o $@ $(LDFLAGS_STATIC) -lpthread

db: build/projdb$(EXE)
	@mkdir -p data
	@if [ -f "$(DB)" ]; then echo "[db] exists, checking schema: $(DB)"; else echo "[db] creating empty db: $(DB)"; fi
	@PROJDB_DB="$(DB)" ./build/projdb$(EXE) init
	@PROJDB_DB="$(DB)" ./build/projdb$(EXE) doctor | sed 's/^/     /'
	@echo
	@echo "OK. next: ./build/projdb$(EXE) scan <root> --apply"

test: build/projdb$(EXE)
	bash tests/acceptance.sh

gate:
	bash tests/privacy_gate.sh

clean:
	rm -rf build/*.o build/projdb build/projdb.exe
