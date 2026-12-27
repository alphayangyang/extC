# extC 编译器（C 实现）
#
# 写这份 C 代码的规矩 = extC 将来要强制的规矩，详见 src/base/ 顶部。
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
PROFILE ?= full
ifeq ($(PROFILE),mir)
EXCLUDE := src/legacy/%
PROFILE_FLAGS := -DEXTC_WITH_LEGACY=0
else ifeq ($(PROFILE),legacy)
EXCLUDE := src/mir/%
PROFILE_FLAGS := -DEXTC_WITH_MIR=0
else ifneq ($(PROFILE),full)
$(error Unknown compiler profile $(PROFILE))
endif
BUILDDIR := $(if $(EXCLUDE),build/$(PROFILE)-only,build)
# `src/` is a tree, not a flat directory (`base/ front/ ast/ types/ plan/ check/ mir/ legacy/`), so
# the sources are found recursively. **The object path keeps the subdirectory name**: a flat
# `build/ast.o` would have collided the moment two directories had a file of the same name,
# and a silent collision is a wrong build, not a compile error.
SRCS     := $(shell find $(SRCDIR) -name '*.c' | sort)
SRCS     := $(filter-out $(EXCLUDE),$(SRCS))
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
INCDIRS  := $(filter-out $(EXCLUDE),$(INCDIRS))
override CFLAGS += $(PROFILE_FLAGS) $(addprefix -I,$(INCDIRS))
DEPS     := $(OBJS:.o=.d)
BIN      := $(if $(EXCLUDE),build/extc-$(PROFILE),$(BUILDDIR)/extc)
EMBED    := $(BUILDDIR)/embed
# The one place the version lives: `VERSION` (a single line, no newline games elsewhere).
# It is turned into a header at build time so `extc --version` and the tarball name can
# never disagree -- two copies of a version is the classic way to ship a wrong one.
VERSIONFILE := VERSION
VERSIONH    := $(BUILDDIR)/version.h
override CFLAGS += -I$(BUILDDIR)

all: $(BIN)

.PHONY: extc-mir extc-legacy
extc-mir extc-legacy:
	$(MAKE) PROFILE=$(@:extc-%=%) all

$(BUILDDIR):
	@mkdir -p $(BUILDDIR)

$(VERSIONH): $(VERSIONFILE) | $(BUILDDIR)
	@printf '#define EXTC_VERSION "%s"\n' "$$(cat $(VERSIONFILE))" > $@

$(OBJDIR)/%.o: $(SRCDIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

$(BIN): $(OBJS)
	$(CC) $(CFLAGS) $^ -o $@

# Both backends use a line table so compile-time tier filtering stays in the emitter.
GC_TEXT := $(patsubst runtime/gc/%.c,$(BUILDDIR)/gc/%.inc,$(wildcard runtime/gc/*.c runtime/gc/experimental/*.c))
.PHONY: gc-runtime
gc-runtime: $(GC_TEXT)
$(OBJDIR)/support/reclaim.o: $(GC_TEXT)
$(BUILDDIR)/gc/%.inc: runtime/gc/%.c $(EMBED)
	@mkdir -p $(dir $@)
	tmp=$@.$$$$; $(EMBED) --lines $< $$tmp && mv $$tmp $@

# Embed the same C sources used by the standalone runtime tests.
$(OBJDIR)/support/bufrt.o: $(BUILDDIR)/rt_memory.inc $(BUILDDIR)/rt_buffer.inc $(BUILDDIR)/rt_plate.inc
$(OBJDIR)/mir/backend/c/emit_arena.o: $(BUILDDIR)/rt_arena_numeric.inc
$(OBJDIR)/mir/backend/c/mir_lease.o: $(BUILDDIR)/rt_lease.inc
$(OBJDIR)/mir/backend/c/mir_c.o: $(BUILDDIR)/std_console.inc
$(BUILDDIR)/std_console.inc: $(STDLIB)/std/sys/console.h $(EMBED)
	./$(EMBED) $< $@ extc_std_console

MIR_PLATFORM := thread wake winsock events sockets wait
$(OBJDIR)/mir/backend/c/mir_c.o $(OBJDIR)/mir/backend/c/emit_arena.o $(OBJDIR)/mir/backend/c/emit_reclaim.o $(OBJDIR)/mir/backend/c/emit_shared.o $(OBJDIR)/mir/backend/c/emit_channels.o: $(addprefix $(BUILDDIR)/rt_,$(addsuffix .inc,\
    arena reclaim reclaim_frames reclaim_shared exit owned plate_scope channels shared $(MIR_PLATFORM)))
$(OBJDIR)/support/os.o: $(BUILDDIR)/rt_dimensions.inc
$(OBJDIR)/mir/backend/c/mir_runtime.o: $(BUILDDIR)/rt_file_open.inc $(BUILDDIR)/rt_terminal.inc $(BUILDDIR)/rt_mode.inc $(BUILDDIR)/rt_clock.inc
$(addprefix $(BUILDDIR)/rt_,$(addsuffix .inc,$(MIR_PLATFORM) clock dimensions file_open)): $(BUILDDIR)/rt_%.inc: runtime/platform/%.h $(EMBED)
	./$(EMBED) $< $@ extc_rt_$*

$(BUILDDIR)/rt_mode.inc: runtime/platform/terminal.h $(EMBED)
	./$(EMBED) $< $@ extc_rt_mode

$(BUILDDIR)/rt_memory.inc: runtime/platform/memory.h $(EMBED)
	./$(EMBED) $< $@ extc_rt_memory

$(BUILDDIR)/rt_%.inc: runtime/%.c $(EMBED)
	./$(EMBED) $< $@ extc_rt_$*

$(OBJDIR)/driver/options.o $(OBJDIR)/driver/pipeline.o: $(VERSIONH)

# 把 stdlib/*.extc 嵌进编译器（prelude 机制，见 PLAN.md 的 T4b）。
# 用 C 写的工具 —— 不引入解释器依赖。
$(EMBED): $(TOOLDIR)/embed.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $< -o $@

$(BUILDDIR)/prelude_data.c: $(STDLIB)/prelude.extc $(EMBED)
	./$(EMBED) $< $@ extc_prelude

$(OBJDIR)/prelude_data.o: $(BUILDDIR)/prelude_data.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

test: $(BIN)
	python3 tests/run.py

.PHONY: check dist
check: test check-backends
	python3 tests/run.py --optimized
	python3 tools/check_distribution.py

dist:
	@python3 tools/check_distribution.py
	@git diff --quiet HEAD -- || { echo "Commit tracked changes before packaging." >&2; exit 1; }
	@mkdir -p dist
	@name="extC-$$(cat VERSION)"; git archive --format=tar.gz --prefix="$$name/" -o "dist/$$name.tar.gz" HEAD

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

.PHONY: all test clean install uninstall

# Keep each profile's dependency files, embedded sources and objects separate.
# The default build continues to contain both pipelines.
.PHONY: check-backend-boundaries
check-backend-boundaries: $(BIN)
	python3 tools/check_backend_boundaries.py $(OBJDIR)

.PHONY: check-backends
check-backends: check-backend-boundaries
	python3 tools/check_backend_builds.py

# Optional validation suite, maintained outside the distribution.
VALIDATION ?= ../extc-validation
.PHONY: check-full benchmark
check-full benchmark: $(BIN)
	python3 tools/validation.py $@ "$(VALIDATION)"

.PHONY: benchmark-comptime benchmark-memory
benchmark-comptime benchmark-memory: $(BIN)
	python3 benchmarks/run.py $(@:benchmark-%=%)

# Optional artwork generator. Normal builds do not require Cairo.
.PHONY: logo
logo: $(BIN)
	./$(BIN) run assets/source/logo.extc
