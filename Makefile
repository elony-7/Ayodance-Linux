# SPDX-License-Identifier: LGPL-2.1-or-later
# NOTE: plain `=` (not `?=`): CXX is a make builtin (default `g++`),
# so `?=` would never assign. Override on the command line instead:
#   make CXX=i686-w64-mingw32-g++
CXX := i686-w64-mingw32-g++
CXX64 ?= x86_64-w64-mingw32-gcc
PROTON_DIR ?=
PREFIX ?=
GAME_DIR ?= $(HOME)/Games/Ayodance

all: build/dwmapi.dll build/dwmapi64.dll

build/dwmapi.dll: build/proxy.o src/dwmapi.def
	mkdir -p build
	$(CXX) -shared -nostartfiles -nodefaultlibs -s -Wl,--entry,DllMain -o $@ $< src/dwmapi.def -lkernel32

build/proxy.o: src/TaskKeyHookWD_proxy.cpp
	mkdir -p build
	$(CXX) -c -O2 -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables -o $@ $<

build/dwmapi64.dll: shim64/dwmapi64.c shim64/dwmapi.def
	mkdir -p build
	$(CXX64) -O2 -shared -nostartfiles -nodefaultlibs -Wl,--entry,DllMain -o $@ shim64/dwmapi64.c shim64/dwmapi.def -lkernel32

install: build/dwmapi.dll build/dwmapi64.dll
	@test -n "$(PROTON_DIR)" || { echo "usage: make install PROTON_DIR=<proton-dir> [PREFIX=<wine-prefix>]"; exit 1; }
	./scripts/install.sh "$(PROTON_DIR)" --dll64 build/dwmapi64.dll $(if $(PREFIX),--prefix "$(PREFIX)")

uninstall:
	@test -n "$(PROTON_DIR)" || { echo "usage: make uninstall PROTON_DIR=<proton-dir> [PREFIX=<wine-prefix>]"; exit 1; }
	./scripts/uninstall.sh "$(PROTON_DIR)" $(if $(PREFIX),--prefix "$(PREFIX)")

clean:
	rm -rf build dist

.PHONY: all install uninstall clean
