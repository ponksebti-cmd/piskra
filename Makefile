# Piskra — a tiny compiled language with an easy, safe, fast backend.
#
# Quickstart:
#   make        — build the piskra compiler (also builds QBE once)
#   make qbe    — build just the QBE backend (requires network on first run)
#   make test   — build + run the test suite
#   make clean

CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wno-unused-parameter
CPPFLAGS ?= -I src -I runtime

SOURCES := $(wildcard src/*.cpp)
ifeq ($(OS),Windows_NT)
EXE     := .exe
BINARY  := piskra.exe
else
EXE     :=
BINARY  := piskra
endif

.PHONY: all piskra qbe test clean

all: piskra

piskra: qbe $(SOURCES) runtime/piskra_dynamic.c runtime/piskra_dynamic.h
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(SOURCES) -o $(BINARY)

qbe: .qbe-build/qbe/qbe$(EXE)

# QBE backend: built from a pinned upstream commit by tools/make_qbe.sh
.qbe-build/qbe/qbe$(EXE): tools/make_qbe.sh
	bash tools/make_qbe.sh

test: piskra
	bash tests/run_tests.sh

clean:
	rm -f $(BINARY)
	rm -rf .qbe-build
