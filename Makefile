# Piskra — native compiler and release build.
#
# Quickstart:
#   make                       build the optimized compiler (and QBE once)
#   make release               explicit release build
#   make install PREFIX=/usr/local
#   make benchmark             run performance benchmarks
#   make benchmark-concurrency run only the concurrency benchmark
#   make clean

CXX ?= g++
PYTHON ?= python3
PREFIX ?= /usr/local
VERSION := $(shell [ -f VERSION ] && cat VERSION || echo 0.1.0)
CXXFLAGS ?= -std=c++17 -O2 -DNDEBUG -Wall -Wno-unused-parameter
CPPFLAGS ?=
INCLUDES := -I src -I runtime
VERSION_FLAGS = -DPISKRA_VERSION=\"$(VERSION)\"

SOURCES := $(wildcard src/*.cpp)
HEADERS := $(wildcard src/*.h)
ifeq ($(OS),Windows_NT)
EXE     := .exe
BINARY  := piskra.exe
else
EXE     :=
BINARY  := piskra
endif

.PHONY: all release qbe benchmark benchmark-concurrency clean install

all: $(BINARY)

release: $(BINARY)

ifeq ($(OS),Windows_NT)
.PHONY: piskra
piskra: $(BINARY)
endif

$(BINARY): .qbe-build/qbe/qbe$(EXE) $(SOURCES) $(HEADERS) runtime/piskra_dynamic.c runtime/piskra_dynamic.h $(wildcard VERSION) Makefile
	$(CXX) $(CPPFLAGS) $(INCLUDES) $(CXXFLAGS) $(VERSION_FLAGS) $(SOURCES) $(LDFLAGS) -o $@

qbe: .qbe-build/qbe/qbe$(EXE)

# QBE backend: built from a pinned upstream commit by tools/make_qbe.sh.
.qbe-build/qbe/qbe$(EXE): tools/make_qbe.sh tools/qbe-const-div.patch tools/qbe-windows.patch
	bash tools/make_qbe.sh

benchmark: $(BINARY)
	$(PYTHON) benchmarks/performance/run.py --runs 7

benchmark-concurrency: $(BINARY)
	$(PYTHON) benchmarks/performance/run.py --concurrency-only --runs 7 --invocations 5

install: $(BINARY)
	install -d "$(DESTDIR)$(PREFIX)/bin" "$(DESTDIR)$(PREFIX)/libexec/piskra" "$(DESTDIR)$(PREFIX)/lib/piskra/runtime/vendor/yyjson"
	install -m755 $(BINARY) "$(DESTDIR)$(PREFIX)/bin/$(BINARY)"
	install -m755 .qbe-build/qbe/qbe$(EXE) "$(DESTDIR)$(PREFIX)/libexec/piskra/qbe$(EXE)"
	install -m644 runtime/*.c runtime/*.cpp runtime/*.h "$(DESTDIR)$(PREFIX)/lib/piskra/runtime/"
	install -m644 runtime/vendor/yyjson/* "$(DESTDIR)$(PREFIX)/lib/piskra/runtime/vendor/yyjson/"

clean:
	rm -f $(BINARY) piskra_out piskra_out.* piskra_*.o piskra_*.ssa piskra_*.ssa.s piskra_*_out piskra_*_out.exe
	rm -rf .qbe-build/qbe
