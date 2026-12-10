CXX ?= i686-w64-mingw32-g++
GAME_DIR ?= /run/media/eleazar/FE2E27122E26C40D/Games/Ayodance

all: build/TaskKeyHookWD.dll

build/proxy.o: src/TaskKeyHookWD_proxy.cpp
	mkdir -p build
	$(CXX) -c -O2 -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables -o $@ $<

build/TaskKeyHookWD.dll: build/proxy.o src/TaskKeyHookWD.def
	$(CXX) -shared -nostartfiles -nodefaultlibs -s -Wl,--entry,DllMain -o $@ build/proxy.o src/TaskKeyHookWD.def -lkernel32

install: build/TaskKeyHookWD.dll
	./scripts/install.sh "$(GAME_DIR)"

uninstall:
	./scripts/uninstall.sh "$(GAME_DIR)"

clean:
	rm -rf build dist

.PHONY: all install uninstall clean
