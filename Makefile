# Piskra — a tiny compiled language with an easy, safe, fast backend.
#
# Quickstart:
#   make        — build the piskra compiler (also builds QBE once)
#   make qbe    — build just the QBE backend (requires network on first run)
#   make test   — build + run the test suite
#   make clean

CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wno-unused-parameter
CPPFLAGS ?= -I src

SOURCES := $(wildcard src/*.cpp)
BINARY  := piskra

.PHONY: all piskra qbe test clean

all: piskra

piskra: qbe $(SOURCES) runtime/piskra_runtime.c runtime/piskra_dynamic.c runtime/piskra_dynamic.h
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(SOURCES) -o $(BINARY)

qbe: .qbe-build/qbe/qbe

# QBE backend: built from a pinned upstream commit by tools/make_qbe.sh
.qbe-build/qbe/qbe: tools/make_qbe.sh
	bash tools/make_qbe.sh

test: piskra
	bash tests/run_tests.sh

clean:
	rm -f $(BINARY)
	rm -rf .qbe-build
