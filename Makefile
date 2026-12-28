# Frontend to the CMake build (CMakeLists.txt). `make` configures on first
# use, builds, and links ./funk to the binary, which the benchmarks and the
# README use. One build directory, build/: changing SANITIZE rebuilds it.
#
#   make                           build ./funk
#   make test                      run the test suite in parallel; ARGS go to ctest,
#                                  e.g. make test ARGS="-R gcdeep" or ARGS="-L ffi"
#   make SANITIZE=undefined test   the same with funk built under UBSan
#   make SANITIZE=address test     under ASan; set ASAN_OPTIONS=detect_leaks=0 on Linux
#   make bench | bench-report      time funk against C; see bench/README.md
#   make install                   install funk, funk-live, the libraries and headers
#                                  into PREFIX, default ~/.local
#   make demo                      play examples/demo.txt through funk-live to the
#                                  default audio output, about 65 s
#   make clap                      build build/clap/funk-live.clap (FUNK_CLAP)
#   make clap-dev                  run the plugin's editor in a minimal host,
#                                  MIDI to the first port, its audio's peak each second
#   make tree-sitter               generate projects/tree-sitter-funk's parser and
#                                  parse every .fk file with it (tree-sitter CLI)
#   make diagrams                  render docs/media/*.d2 to .svg and .pdf (d2; each
#                                  file sets its layout engine, tala)
#   make clean                     remove build/ and ./funk

CMAKE ?= cmake
BUILD_TYPE ?= RelWithDebInfo
SANITIZE ?=
JOBS ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
ARGS ?=
PREFIX ?= $(HOME)/.local
D2 ?= d2
DIAGRAMS := $(wildcard docs/media/*.d2)
BUILD := build
GENERATOR := $(if $(shell command -v ninja 2>/dev/null),Ninja,Unix Makefiles)

all: funk

$(BUILD)/CMakeCache.txt:
	$(CMAKE) -S . -B $(BUILD) -G "$(GENERATOR)" -DCMAKE_BUILD_TYPE=$(BUILD_TYPE)

funk: $(BUILD)/CMakeCache.txt
	$(CMAKE) -S . -B $(BUILD) -DFUNK_SANITIZE=$(SANITIZE) >/dev/null
	$(CMAKE) --build $(BUILD)
	ln -sf $(BUILD)/funk funk

test: funk
	ctest --test-dir $(BUILD) -j $(JOBS) --output-on-failure $(ARGS)

bench: funk
	python3 bench/bench.py run

bench-report:
	python3 bench/bench.py report

# --print: no MIDI port, which a build without libremidi cannot open
demo: funk
	./$(BUILD)/funk-live --audio --print --cycle 2000 --script examples/demo.txt

clap: $(BUILD)/CMakeCache.txt
	$(CMAKE) -S . -B $(BUILD) -DFUNK_CLAP=ON >/dev/null
	$(CMAKE) --build $(BUILD)

# On macOS a .clap is a bundle; dlopen needs the binary inside it
ifeq ($(shell uname),Darwin)
CLAP_BIN = $(BUILD)/clap/funk-live.clap/Contents/MacOS/funk-live
else
CLAP_BIN = $(BUILD)/clap/funk-live.clap
endif
clap-dev: clap
	./$(BUILD)/clap_dev_host $(CLAP_BIN) --meter

tree-sitter:
	$(MAKE) -C projects/tree-sitter-funk check

diagrams: $(DIAGRAMS:.d2=.svg) $(DIAGRAMS:.d2=.pdf)

docs/media/%.svg: docs/media/%.d2
	$(D2) $< $@

docs/media/%.pdf: docs/media/%.d2
	$(D2) $< $@

install: funk
	$(CMAKE) --install $(BUILD) --prefix $(PREFIX)

clean:
	rm -rf build funk

.PHONY: all funk test bench bench-report demo clap clap-dev tree-sitter diagrams install clean
