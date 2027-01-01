CC       ?= gcc
CSTD     ?= -std=c11
CFLAGS   ?= $(CSTD) -Wall -Wextra -Wpedantic -O1
DEPFLAGS := -MMD -MP
SRCDIR   := src
TOOLDIR  := tools
STDLIB   := stdlib
# MIR is the sole pipeline. Retired implementations do not participate in
# either the compiler or the embedded editor archive.
ifneq ($(filter legacy classic,$(PROFILE)),)
$(error PROFILE=$(PROFILE) has been retired. Only MIR is available)
endif
BUILDDIR := build
# `src/` is a tree, not a flat directory (`base/ front/ ast/ types/ plan/ check/ mir/`), so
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
override CFLAGS += $(addprefix -I,$(INCDIRS))
DEPS     := $(OBJS:.o=.d)
BIN      := $(BUILDDIR)/extc
EMBED    := $(BUILDDIR)/embed
# The one place the version lives: `VERSION` (a single line, no newline games elsewhere).
# It is turned into a header at build time so `extc --version` and the tarball name can
# never disagree -- two copies of a version is the classic way to ship a wrong one.
VERSIONFILE := VERSION
VERSIONH    := $(BUILDDIR)/version.h
override CFLAGS += -I$(BUILDDIR)

all: $(BIN)
# Once the optional editor library is installed in this build directory,
# keep its semantic producer in sync with the CLI on incremental builds.
all: $(wildcard $(BUILDDIR)/libextc-editor.a)

$(BUILDDIR):
	@mkdir -p $(BUILDDIR)

$(VERSIONH): $(VERSIONFILE) | $(BUILDDIR)
	@printf '#define EXTC_VERSION "%s"\n' "$$(cat $(VERSIONFILE))" > $@

$(OBJDIR)/%.o: $(SRCDIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

# The compiler and its embedded editor library must agree on the exact
# semantic producer. Missing digest tools disable cross-client disk reuse.
SEMANTIC_ID := $(BUILDDIR)/semantic_version.h
SEMANTIC_FILES := $(sort $(SRCS) $(shell find src include -name '*.h' -o -name '*.inc')) stdlib/prelude.extc $(wildcard stdlib/std/sys/*.inc) stdlib/std/sys/process.extabi VERSION
$(SEMANTIC_ID): $(SEMANTIC_FILES) Makefile | $(BUILDDIR)
	@set -e; id=; \
	  if command -v sha256sum >/dev/null 2>&1; then sum=sha256sum; \
	  elif command -v shasum >/dev/null 2>&1; then sum='shasum -a 256'; else sum=; fi; \
	  if test -n "$$sum"; then \
	    $$sum $(SEMANTIC_FILES) > $@.inputs; \
	    id=$$({ echo 'mir $(FORGE_TARGET)'; cat $@.inputs; } | $$sum); id=$${id%% *}; \
	  fi; \
	  printf '#define EXTC_SEMANTIC_ID "%s"\n' "$$id" > $@.tmp; mv $@.tmp $@

$(OBJDIR)/driver/forge_facts.o: $(SEMANTIC_ID)
$(OBJDIR)/driver/forge_facts.o: override CFLAGS += -DEXTC_SEMANTIC_VERSION

# Project commands are optional for direct compiler use. Refresh their files
# even if all compiler objects are up to date, without relinking for a script edit.
FORGE_BINDINGS := $(wildcard tools/bindings/*.toml tools/bindings/*.extc tools/bindings/*.c)
FORGE_DATA := $(patsubst tools/%,$(BIN).forge/%,$(FORGE_BINDINGS))
FORGE_RECIPES := $(patsubst tools/%,$(BIN).forge/%,$(wildcard tools/bindings/recipes/*.extc))

$(BIN).forge/bindings/%: tools/bindings/%
	@mkdir -p $(@D)
	@cp $< $@.$$$$ && mv $@.$$$$ $@

# Build the C compiler once, then use this exact executable to compile the
# native Forge commands. Keep $(BIN) usable as a direct target after removing
# a tool or editing its sources. Cross compilers can set FORGE_BOOTSTRAP=0.
FORGE_HOST := $(if $(filter Windows_NT,$(OS)),Windows,$(shell uname -s 2>/dev/null))
FORGE_TARGET := $(shell $(CC) -dumpmachine 2>/dev/null)
FORGE_WINDOWS := $(or $(findstring mingw,$(FORGE_TARGET)),$(findstring windows,$(FORGE_TARGET)))
FORGE_BOOTSTRAP ?= $(if $(filter Linux Darwin,$(FORGE_HOST)),$(if $(FORGE_WINDOWS),0,1),0)
ifeq ($(FORGE_BOOTSTRAP),1)
ifneq ($(wildcard tools/forge_extc/main.extc),)
FORGE_NATIVE := $(BIN).forge/native
FORGE_SEED := $(BUILDDIR)/forge-seed
FORGE_STDLIB := $(shell find $(STDLIB) -type f -name '*.extc' | sort)

$(FORGE_SEED): $(OBJS)
	$(CC) $(CFLAGS) $^ -o $@

FORGE_SUPPORT := $(wildcard tools/forge_extc/*.c) src/base/sha256.c src/base/sha256.h
$(FORGE_NATIVE): $(FORGE_SEED) Makefile $(wildcard tools/forge_extc/*.extc) $(FORGE_STDLIB) $(FORGE_SUPPORT)
	@grep -Fxq "const VERSION = \"$$(cat VERSION)\"" tools/forge_extc/cli.extc || { echo "Forge version mismatch" >&2; exit 1; }
	@mkdir -p $(@D)
	@set -e; c=$(BUILDDIR)/forge-native.c; tmp=$$c.$$$$.c; exe=$@.$$$$; \
	  trap 'rm -f "$$tmp" "$$exe"' EXIT; \
	  EXTC_STD="$(abspath $(STDLIB))" $(FORGE_SEED) --remap-path-prefix "$(CURDIR)=." --backend=mir -Wno-narrow-arith -o "$$tmp" tools/forge_extc/main.extc; \
	  if test -x "$@" && test -z "$(filter $(FORGE_SUPPORT),$?)" && cmp -s "$$tmp" "$$c"; then \
	    touch "$@"; \
	  else \
	    $(CC) $(CSTD) -O1 -fwrapv -Isrc/base "$$tmp" $(filter %.c,$(FORGE_SUPPORT)) -lm $(if $(filter Linux,$(FORGE_HOST)),-ldl) -o "$$exe"; \
	    mv "$$tmp" "$$c"; mv "$$exe" "$@"; \
	  fi
endif
endif

ifneq ($(FORGE_NATIVE),)
$(BIN).forge/profiles.bin: $(FORGE_NATIVE) $(FORGE_DATA) $(FORGE_RECIPES) Makefile
	@$(FORGE_NATIVE) --freeze-profiles
	@chmod 644 "$@"

$(BIN): $(FORGE_SEED) | $(BIN).forge/profiles.bin
	@cp $< $@.$$$$ && mv $@.$$$$ $@
else
# Compatibility distribution for hosts that cannot run a native bootstrap.
$(BIN): $(OBJS) | $(FORGE_DATA) $(FORGE_RECIPES)
	$(CC) $(CFLAGS) $^ -o $@
endif

# The runtime uses a line table so compile-time tier filtering stays in the emitter.
GC_TEXT := $(patsubst runtime/gc/%.c,$(BUILDDIR)/gc/%.inc,$(wildcard runtime/gc/*.c runtime/gc/experimental/*.c))
.PHONY: gc-runtime
gc-runtime: $(GC_TEXT)
$(OBJDIR)/support/reclaim.o: $(GC_TEXT)
$(BUILDDIR)/gc/%.inc: runtime/gc/%.c $(EMBED)
	@mkdir -p $(dir $@)
	tmp=$@.$$$$; $(EMBED) --lines $< $$tmp && mv $$tmp $@

# Embed the same C sources used by the standalone runtime tests.
$(OBJDIR)/support/bufrt.o: $(BUILDDIR)/rt_memory.inc $(BUILDDIR)/rt_buffer.inc $(BUILDDIR)/rt_plate.inc
$(OBJDIR)/mir/backend/c/emit_arena.o: $(BUILDDIR)/rt_arena_numeric.inc $(BUILDDIR)/rt_joint.inc
$(OBJDIR)/mir/backend/c/mir_lease.o: $(BUILDDIR)/rt_lease.inc
$(OBJDIR)/mir/backend/c/mir_c.o: $(BUILDDIR)/std_console.inc $(BUILDDIR)/std_display.inc $(BUILDDIR)/rt_storage.inc
$(BUILDDIR)/std_display.inc: $(STDLIB)/std/sys/display.h $(EMBED)
	./$(EMBED) $< $@ extc_std_display
$(BUILDDIR)/std_console.inc: $(STDLIB)/std/sys/console.h $(EMBED)
	./$(EMBED) $< $@ extc_std_console

MIR_PLATFORM := thread wake winsock events sockets wait
$(OBJDIR)/mir/backend/c/mir_c.o $(OBJDIR)/mir/backend/c/emit_arena.o $(OBJDIR)/mir/backend/c/emit_reclaim.o $(OBJDIR)/mir/backend/c/emit_shared.o $(OBJDIR)/mir/backend/c/emit_channels.o: $(addprefix $(BUILDDIR)/rt_,$(addsuffix .inc,\
    arena reclaim reclaim_frames reclaim_shared exit owned plate_scope channels shared $(MIR_PLATFORM)))
$(OBJDIR)/support/os.o: $(BUILDDIR)/rt_dimensions.inc
$(OBJDIR)/mir/backend/c/mir_runtime.o: $(BUILDDIR)/rt_files.inc $(BUILDDIR)/rt_process.inc $(BUILDDIR)/rt_path.inc $(BUILDDIR)/rt_file_open.inc $(BUILDDIR)/rt_terminal.inc $(BUILDDIR)/rt_mode.inc $(BUILDDIR)/rt_clock.inc
$(addprefix $(BUILDDIR)/rt_,$(addsuffix .inc,$(MIR_PLATFORM) clock dimensions file_open files path process)): $(BUILDDIR)/rt_%.inc: runtime/platform/%.h $(EMBED)
	./$(EMBED) $< $@ extc_rt_$*

$(BUILDDIR)/rt_mode.inc: runtime/platform/terminal.h $(EMBED)
	./$(EMBED) $< $@ extc_rt_mode

$(BUILDDIR)/rt_memory.inc: runtime/platform/memory.h $(EMBED)
	./$(EMBED) $< $@ extc_rt_memory

$(BUILDDIR)/rt_channels.inc $(BUILDDIR)/rt_shared.inc: $(BUILDDIR)/rt_%.inc: $(STDLIB)/std/sys/%.h $(EMBED)
	./$(EMBED) $< $@ extc_rt_$*

$(BUILDDIR)/rt_%.inc: runtime/%.c $(EMBED)
	./$(EMBED) $< $@ extc_rt_$*

$(OBJDIR)/driver/options.o $(OBJDIR)/driver/pipeline.o: $(VERSIONH)

# 把 stdlib/*.extc 嵌进编译器（prelude 机制）。
# 用 C 写的工具 —— 不引入解释器依赖。
$(EMBED): $(TOOLDIR)/embed.c | $(BUILDDIR)
	$(CC) $(CFLAGS) $< -o $@

$(BUILDDIR)/prelude_data.c: $(STDLIB)/prelude.extc $(STDLIB)/std/sys/process.extabi $(EMBED)
	./$(EMBED) $< $@.tmp extc_prelude
	./$(EMBED) $(STDLIB)/std/sys/process.extabi $@.tmp extc_process --append
	mv $@.tmp $@

$(OBJDIR)/prelude_data.o: $(BUILDDIR)/prelude_data.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

.PHONY: editor-lib
editor-lib: $(BUILDDIR)/libextc-editor.a
$(BUILDDIR)/libextc-editor.a: $(filter-out $(OBJDIR)/main.o,$(OBJS))
	$(AR) rcs $@.tmp $^
	mv $@.tmp $@

# Opt-in host SDK. Never replace another build's published files.
STD_SDK ?= $(BUILDDIR)/std-sdk
.PHONY: std-sdk
std-sdk: $(BIN)
	EXTC="$(abspath $(BIN))" CC="$(CC)" AR="$(AR)" python3 -B tools/extstd.py -o "$(STD_SDK)"
	EXTC="$(abspath $(BIN))" python3 -B tools/extstd.py -o "$(STD_SDK)" --verify

test: $(BIN)
	python3 tests/run.py

.PHONY: check dist
check: test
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
	install -d "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(SHAREDIR)"
	install -m 755 $(BIN) "$(DESTDIR)$(BINDIR)/extc"
	if test -n "$(FORGE_NATIVE)"; then \
	  install -d "$(DESTDIR)$(BINDIR)/extc.forge"; \
	  install -m 755 $(FORGE_NATIVE) "$(DESTDIR)$(BINDIR)/extc.forge/native"; \
	  install -m 644 $(BIN).forge/profiles.bin "$(DESTDIR)$(BINDIR)/extc.forge/"; \
	  cp -R $(BIN).forge/bindings "$(DESTDIR)$(BINDIR)/extc.forge/"; \
	fi
	cp -R $(STDLIB)/. "$(DESTDIR)$(SHAREDIR)/"
	@printf 'installed: %s/extc (stdlib in %s)\n' "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(SHAREDIR)"

uninstall:
	rm -f "$(DESTDIR)$(BINDIR)/extc"
	rm -rf "$(DESTDIR)$(BINDIR)/extc.forge"
	rm -rf "$(DESTDIR)$(SHAREDIR)"

clean:
	rm -rf $(BUILDDIR)

-include $(DEPS)

.PHONY: all test clean install uninstall

.PHONY: benchmark-comptime benchmark-memory
benchmark-comptime benchmark-memory: $(BIN)
	python3 benchmarks/run.py $(@:benchmark-%=%)

# Optional artwork generator. Normal builds do not require Cairo.
.PHONY: logo
logo: $(BIN)
	./$(BIN) run assets/source/logo.extc
