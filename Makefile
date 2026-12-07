CXX ?= c++
ifndef LLVM_PREFIX
llvm_config := $(shell for tool in llvm-config-19 llvm-config19 llvm-config; do \
	version=$$($$tool --version 2>/dev/null) || continue; \
	if [ "$${version%%.*}" = 19 ]; then echo $$tool; break; fi; \
done)
ifneq ($(llvm_config),)
llvm_include := $(shell $(llvm_config) --includedir)
llvm_lib := $(shell $(llvm_config) --libdir)
endif
endif

LLVM_PREFIX ?= /usr/lib/llvm-19
llvm_include ?= $(LLVM_PREFIX)/include
llvm_lib ?= $(LLVM_PREFIX)/lib
CLANG_CPPFLAGS ?= -I"$(llvm_include)"
CLANG_LDLIBS ?= -L"$(llvm_lib)" -lclang
CXXFLAGS ?= -O2 -g
SOURCES := src/main.cpp src/types.cpp src/frontend.cpp src/analysis.cpp src/merge.cpp src/suppression.cpp
OBJECTS := $(SOURCES:src/%.cpp=build/%.o)

.PHONY: all test test-editor demo
all: build/excheck

build/.libclang-headers: Makefile
	@mkdir -p build
	@printf '%s\n' '#include <clang-c/Index.h>' '#include <clang-c/CXCompilationDatabase.h>' | \
		$(CXX) $(CPPFLAGS) $(CLANG_CPPFLAGS) $(CXXFLAGS) -std=c++20 -x c++ -E -o /dev/null - || { \
		printf '%s\n' 'Excheck requires the libclang 19 development headers.' \
			'Debian/Ubuntu with LLVM 19: sudo apt install libclang-19-dev' \
			'For a custom installation: make LLVM_PREFIX=/path/to/llvm-19' >&2; exit 1; }
	@touch $@

build/%.o: src/%.cpp $(wildcard src/*.hpp) Makefile | build/.libclang-headers
	$(CXX) $(CPPFLAGS) $(CLANG_CPPFLAGS) $(CXXFLAGS) -std=c++20 -pthread -Wall -Wextra -Wpedantic -c $< -o $@

build/excheck: $(OBJECTS)
	$(CXX) $(LDFLAGS) $^ $(CLANG_LDLIBS) -pthread -o $@

test: build/excheck
	python3 tests/test.py

test-editor:
	python3 tests/clangd_completion.py

demo: build/excheck
	build/excheck examples/demo.cpp -- -Iinclude
