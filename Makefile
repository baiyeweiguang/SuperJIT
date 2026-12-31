CXX ?= c++
OUT ?= build
.DEFAULT_GOAL := all
# Favor a small cold path. Allow callers to override the complete optimization profile.
ifeq ($(origin CXXFLAGS),undefined)
SIZE_OPT := $(shell $(CXX) -Oz -x c++ -fsyntax-only /dev/null >/dev/null 2>&1 && echo -Oz || echo -Os)
CXXFLAGS := $(SIZE_OPT) -DNDEBUG
$(OUT)/vm.o $(OUT)/heap.o $(OUT)/builtins.o $(OUT)/numeric.o: CXXFLAGS := -O2 -DNDEBUG
endif
ifeq ($(shell uname -s),Linux)
ifneq ($(wildcard $(shell $(CXX) -print-file-name=libstdc++.a)),)
RUNTIME_LINK ?= -static-libstdc++ -static-libgcc
endif
endif
LDLIBS += -pthread
ifeq ($(shell uname -s),Linux)
LDLIBS += -ldl
# Only use packed relocations when the native linker and libc both support them.
GLIBC_MINOR := $(shell getconf GNU_LIBC_VERSION 2>/dev/null | sed -n 's/^glibc 2\.//p')
ifneq ($(GLIBC_MINOR),)
ifneq ($(shell test "$(GLIBC_MINOR)" -ge 36 && $(CXX) -Wl,--help 2>/dev/null | grep -m1 pack-relative-relocs),)
CLI_FLAGS += -Wl,-z,pack-relative-relocs
endif
ifeq ($(findstring sanitize,$(CXXFLAGS) $(LDFLAGS)),)
LAZY_MATH ?= 1
# Only GNU BFD ld supports this layout across all our target versions.
# Optional for the standalone CLI. The static library needs no linker script.
ifneq ($(shell $(CXX) $(LDFLAGS) -Wl,--version 2>/dev/null | grep -m1 '^GNU ld '),)
CLI_LAYOUT ?= 1
endif
endif
endif
endif
ifeq ($(shell uname -s),Darwin)
ifeq ($(findstring sanitize,$(CXXFLAGS) $(LDFLAGS)),)
CLI_LAYOUT ?= 1
endif
ifeq ($(CLI_LAYOUT),1)
LAYOUT := $(OUT)/cli.order
CLI_FLAGS += -Wl,-order_file,$(LAYOUT)
endif
else ifeq ($(CLI_LAYOUT),1)
LAYOUT := src/cli-optional.ld src/cli-text.ld src/cli-data.ld
CLI_FLAGS += -Wl,-z,now $(addprefix -Wl$(comma)-T$(comma),$(LAYOUT))
endif
FLAGS = -MMD -MP $(COMMON)
COMMON = -pthread -std=c++20 -Isrc -Iinclude -Wall -Wextra -Wpedantic -ffp-contract=off -fno-rtti -ffunction-sections -fdata-sections
LDSECTIONS = $(if $(filter Darwin,$(shell uname -s)),-Wl$(comma)-dead_strip,-Wl$(comma)--gc-sections)
comma := ,
SRC := $(filter-out src/main.cpp src/zygote.cpp src/ipc_cli.cpp src/lazy_math.cpp,$(wildcard src/*.cpp))
# Keep paths used during CLI startup and IPC close in the image. Loading
# a small module should not fault in every optional tool implementation.
BASE := $(addprefix $(OUT)/,heap.o imports.o engine.o compiler.o vm.o numeric.o builtins.o functions.o)
OBJ := $(BASE) $(filter-out $(BASE),$(patsubst src/%.cpp,$(OUT)/%.o,$(SRC)))
CLI := $(OUT)/main.o $(OUT)/zygote.o
# Derive Mach-O names from this build, including the selected libc++ ABI.
# Restrict ordering to the CLI. Keep optional compilers, tools and reporting
# out of the startup cluster. The linker still dead-strips unused functions.
NM ?= nm
$(OUT)/cli.order: $(CLI) $(BASE) $(OUT)/os.o $(OUT)/jit.o Makefile
	$(NM) -p $(filter %.o,$^) > $@.nm
	awk '$$2 ~ /^[Tt]$$/ && $$3 ~ /^(_main$$|__?Z.*2sj)/ && \
	     $$3 !~ /cold|encode_issue|describe_tools|5stats|append_stats|append_counter|compile_record|Recursive|Assembler|RecordBody|translate|RegionJit[57](prepare|enter|recurse)|dump/ && \
	     !seen[$$3]++ {print $$3}' $@.nm > $@
	$(RM) $@.nm
ifeq ($(LAZY_MATH),1)
MATH_OBJ := $(OUT)/lazy_math.o
# Derive the linker list and the wrappers from a single set of typed definitions.
CLI_FLAGS += $(shell $(NM) $(OUT)/lazy_math.o | sed -n 's/.* T __wrap_/ -Wl,--wrap=/p')
$(OUT)/lazy_math.o: src/lazy_math.cpp Makefile | $(OUT)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -c $< -o $@
endif
.PHONY: all check format format-check tidy
all: $(OUT)/sj $(OUT)/libsuperjit.a $(OUT)/superjit-ipc-cli
ifeq ($(OUT),build)
all: sj superjit-ipc-cli
sj superjit-ipc-cli: %: build/%
	@test -e "$@" || ln -s "$<" "$@"
endif
.PHONY: test ipc-cli clean
test: check
ipc-cli: $(if $(filter build,$(OUT)),superjit-ipc-cli,$(OUT)/superjit-ipc-cli)
clean:
	$(RM) $(OUT)/cli.order $(OUT)/cli.order.nm $(OBJ) $(CLI) $(MATH_OBJ) $(OBJ:.o=.d) $(CLI:.o=.d) $(MATH_OBJ:.o=.d) $(OUT)/sj $(OUT)/libsuperjit.a $(OUT)/superjit-ipc-cli $(OUT)/example-host $(OUT)/embed.o.cobj
ifeq ($(OUT),build)
	@for f in sj superjit-ipc-cli; do if test -L "$$f"; then $(RM) "$$f"; fi; done
endif
$(OUT)/superjit-ipc-cli: src/ipc_cli.cpp Makefile | $(OUT)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++20 -Wall -Wextra -Wpedantic $< $(LDFLAGS) $(LDSECTIONS) -o $@
$(OUT):
	mkdir -p $@
FRONTEND := src/compiler.cpp src/code.hpp src/parser.hpp src/numtype.hpp src/parse_number.hpp src/module_cache.cpp
FFI_CFLAGS ?= $(shell pkg-config --cflags libffi 2>/dev/null)
# Script arithmetic observes IEEE values, never libm errno. Keep sqrt in hardware.
$(OUT)/numbers.o: override CPPFLAGS += -fno-math-errno
$(OUT)/ffi.o: override CPPFLAGS += $(FFI_CFLAGS)
$(OUT)/module_cache.o: $(FRONTEND)
$(OUT)/module_cache.o: override CPPFLAGS += -DSJ_FRONTEND_VERSION=$(shell cat $(FRONTEND) | cksum | cut -d' ' -f1)u
$(OUT)/%.o: src/%.cpp Makefile | $(OUT)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(FLAGS) -c $< -o $@
$(OUT)/sj: $(CLI) $(OBJ) $(MATH_OBJ) $(LAYOUT)
	$(CXX) $(filter %.o,$^) $(LDFLAGS) $(CLI_FLAGS) $(RUNTIME_LINK) $(LDSECTIONS) $(LDLIBS) -o $@
$(OUT)/libsuperjit.a: $(OBJ)
	$(AR) rcs $@ $^
$(OUT)/embed.o.cobj: examples/embed.c src/sj.h | $(OUT)
	$(CC) -Isrc -std=c11 -O2 -c $< -o $@
$(OUT)/example-host: $(OUT)/embed.o.cobj $(OUT)/libsuperjit.a
	$(CXX) $^ $(LDFLAGS) $(LDLIBS) -o $@
check: all $(OUT)/example-host
	@test "$$($(OUT)/sj examples/hello.sj)" = "hello from SuperJIT 13 super 4 2"
	@set -e; for module in stdlib/std/*.sj; do $(OUT)/sj --check "$$module"; done
	@test "$$(printf 'import "std/map" as M; print(M.values(M.new_map("k", 7)))' | $(OUT)/sj -)" = '[7]'
	@test "$$(printf 'import "./stdlib/std/path" as P; print(P.join("a","b"))' | $(OUT)/sj -)" = 'a/b'
	$(OUT)/example-host
	@test "$$($(OUT)/sj --input '{"rows":[{"status":"open","cents":99,"id":7}],"minCents":50}' examples/orders.sj)" = '{"ids":[7],"inspected":1}'
	@test "$$(printf 'let i=0; while(i<10000){i+=1};print(i)' | $(OUT)/sj -)" = 10000

CLANG_FORMAT ?= clang-format
CLANG_TIDY ?= clang-tidy
FORMAT_SOURCES := $(wildcard src/*.cpp src/*.hpp src/*.h include/*.h examples/*.c)
format:
	$(CLANG_FORMAT) -i $(FORMAT_SOURCES)
format-check:
	$(CLANG_FORMAT) --dry-run --Werror $(FORMAT_SOURCES)
TIDY_TARGETS := $(patsubst src/%.cpp,tidy-%,$(wildcard src/*.cpp))
.PHONY: $(TIDY_TARGETS)
tidy: $(TIDY_TARGETS)
$(TIDY_TARGETS): tidy-%: src/%.cpp
	$(CLANG_TIDY) --quiet $< -- $(COMMON) $(CPPFLAGS) $(FFI_CFLAGS)

-include $(OBJ:.o=.d) $(CLI:.o=.d) $(MATH_OBJ:.o=.d)
-include local.mk
