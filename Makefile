# extC 编译器（C 实现）
#
# 写这份 C 代码的规矩 = extC 将来要强制的规矩，详见 src/base.h 顶部。
#
# ⚠️ `-MMD -MP` 生成头文件依赖，**不能去掉**。
#    踩过：改 ast.h 让 sizeof(StructDef) 变了，但只有部分 .o 重编，
#    结果新旧 ABI 混在一起 → 段错误，而且症状看起来像代码 bug。

CC       ?= gcc
CSTD     ?= -std=c11
CFLAGS   ?= $(CSTD) -Wall -Wextra -Wpedantic -O1 -g
DEPFLAGS := -MMD -MP
SRCDIR   := src
TOOLDIR  := tools
STDLIB   := stdlib
BUILDDIR := build
# `src/` is a tree, not a flat directory (`base/ front/ ast/ types/ plan/ check/ back/`), so
# the sources are found recursively. **The object path keeps the subdirectory name**: a flat
# `build/ast.o` would have collided the moment two directories had a file of the same name,
# and a silent collision is a wrong build, not a compile error.
SRCS     := $(shell find $(SRCDIR) -name '*.c' | sort)
GENSRC   := $(BUILDDIR)/prelude_data.c
# The objects live under `build/obj/`, **not** directly under `build/`: `extc --run` writes the
# program's generated C and binary into `build/` (`build/types.c`, `build/types`), and a
# subdirectory named after a source directory (`build/types/`) made the linker fail with
# "cannot open output file build/types: Is a directory". Two users of one directory is the bug;
# the object tree moving one level down is the fix.
OBJDIR   := $(BUILDDIR)/obj
OBJS     := $(patsubst $(SRCDIR)/%.c,$(OBJDIR)/%.o,$(SRCS)) $(OBJDIR)/prelude_data.o
# Every directory of the tree is on the include path, so a file may keep naming its
# neighbours by basename (`#include "ast.h"`) no matter which subdirectory they sit in.
INCDIRS  := $(sort $(dir $(shell find $(SRCDIR) -name '*.h')))
CFLAGS   += $(addprefix -I,$(INCDIRS))
DEPS     := $(OBJS:.o=.d)
BIN      := $(BUILDDIR)/extc
EMBED    := $(BUILDDIR)/embed
# The one place the version lives: `VERSION` (a single line, no newline games elsewhere).
# It is turned into a header at build time so `extc --version` and the tarball name can
# never disagree -- two copies of a version is the classic way to ship a wrong one.
VERSIONFILE := VERSION
VERSIONH    := $(BUILDDIR)/version.h
CFLAGS   += -I$(BUILDDIR)

all: $(BIN)

$(BUILDDIR):
	@mkdir -p $(BUILDDIR)

$(VERSIONH): $(VERSIONFILE) | $(BUILDDIR)
	@printf '#define EXTC_VERSION "%s"\n' "$$(cat $(VERSIONFILE))" > $@

$(OBJDIR)/%.o: $(SRCDIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

$(BIN): $(OBJS)
	$(CC) $(CFLAGS) $^ -o $@

# Only `src/main.c` prints the version, so only it needs the header.
$(OBJDIR)/main.o: $(VERSIONH)

# 把 stdlib/*.extc 嵌进编译器（prelude 机制，见 PLAN.md 的 T4b）。
# 用 C 写的工具 —— 不引入解释器依赖。
$(EMBED): $(TOOLDIR)/embed.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $< -o $@

$(BUILDDIR)/prelude_data.c: $(STDLIB)/prelude.extc $(EMBED)
	./$(EMBED) $< $@ extc_prelude

$(OBJDIR)/prelude_data.o: $(BUILDDIR)/prelude_data.c
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

test: $(BIN)
	./tests/run.sh

# 重取 `docs/README.md` 里那几个数字。**数字只由命令产生，不手抄** —— 本仓库以前每一份过期的
# 状态，都是在别的文档里手抄的一份副本。rc 不过管道（`cmd | tail -1; echo $?` 拿到的是 `tail` 的），
# 所以先把输出落盘再取末行。
# 只跑 precommit 一档：它已经覆盖 tests/run.sh 的全部 380 例（以前这里把同一套跑两遍，白花 ≈110s）。
# 顺便记两个时间：本次墙钟、上一次全绿时间（build/status-last-green 只在 rc=0 时更新）。
status: $(BIN)
	@start=$$(date +%s); \
	  ./check.sh precommit > $(BUILDDIR)/status-check.log 2>&1; rc=$$?; \
	  end=$$(date +%s); \
	  printf 'check.sh precommit: %s   (rc=%d, 墙钟 %ds)\n' "$$(tail -1 $(BUILDDIR)/status-check.log)" "$$rc" "$$((end-start))"; \
	  if [ $$rc -eq 0 ]; then date '+%Y-%m-%d %H:%M:%S' > $(BUILDDIR)/status-last-green; fi
	@printf '上次全绿       : %s\n' "$$(cat $(BUILDDIR)/status-last-green 2>/dev/null || echo '（无记录 —— 本机还没跑绿过 precommit）')"
	@printf 'git 未 push     : %s 个 commit\n' "$$(git rev-list --count @{u}..HEAD 2>/dev/null || echo '无上游')"

# `make install PREFIX=~/.local` puts the binary in <prefix>/bin and the standard library
# in <prefix>/stdlib -- that second path is not a choice: the compiler finds the standard
# library at `<directory of the extc binary>/../stdlib` (or `$EXTC_STD`), so an install
# that drops the library anywhere else produces a compiler that cannot compile `use std::io`.
PREFIX   ?= /usr/local
DESTDIR  ?=
BINDIR   := $(PREFIX)/bin
SHAREDIR := $(PREFIX)/stdlib

install: $(BIN)
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(SHAREDIR)
	install -m 755 $(BIN) $(DESTDIR)$(BINDIR)/extc
	cp -R $(STDLIB)/. $(DESTDIR)$(SHAREDIR)/
	@printf 'installed: %s/extc (stdlib in %s)\n' "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(SHAREDIR)"

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/extc
	rm -rf $(DESTDIR)$(SHAREDIR)

clean:
	rm -rf $(BUILDDIR)

-include $(DEPS)

.PHONY: all test status clean install uninstall
