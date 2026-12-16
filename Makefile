MINGW_CXX := x86_64-w64-mingw32-g++
HOST_CXX  := g++

VERSION      := 2.3.2
DIST_NAME    := Thunder-Spear-AOT3-Linux-v$(VERSION)
WIN_DIST     := Thunder-Spear-AOT3-Windows-v$(VERSION)

DLL_TARGET    := build/aot3_linux_port.dll
DAEMON_TARGET := build/aot3-io-daemon

DLL_SRCS := \
	src/plugin_main.cpp \
	src/ipc_shm.cpp \
	src/cpu_topology.cpp \
	src/engine_patches.cpp \
	src/vfs_fastpath.cpp \
	src/vfs_mmap_cache.cpp \
	src/thread_scheduler.cpp \
	src/dxgi_streamline_hook.cpp \
	src/media_fix.cpp

DLL_CXXFLAGS := -O3 -Wall -Wextra -std=c++17 -DUNICODE -D_UNICODE
DLL_LDFLAGS  := -shared -static -static-libgcc -static-libstdc++ -lwinmm -ldxgi -Wl,--subsystem,windows

DAEMON_SRC      := daemon/aot3_io_daemon.cpp
DAEMON_CXXFLAGS := -O3 -Wall -Wextra -std=c++20 -pthread

.PHONY: all clean release

all: $(DLL_TARGET) $(DAEMON_TARGET)

$(DLL_TARGET): $(DLL_SRCS) src/iat_utils.h src/ipc_shm.h src/cpu_topology.h src/engine_patches.h src/vfs_fastpath.h src/vfs_mmap_cache.h src/thread_scheduler.h src/dxgi_streamline_hook.h src/media_fix.h
	@mkdir -p build
	$(MINGW_CXX) $(DLL_CXXFLAGS) $(DLL_SRCS) -o $(DLL_TARGET) $(DLL_LDFLAGS)

$(DAEMON_TARGET): $(DAEMON_SRC) src/ipc_shm.h
	@mkdir -p build
	$(HOST_CXX) $(DAEMON_CXXFLAGS) $(DAEMON_SRC) -o $(DAEMON_TARGET)

release: all
	@rm -rf dist/$(DIST_NAME)
	@mkdir -p dist/$(DIST_NAME)/plugins dist/$(DIST_NAME)/bin dist/$(DIST_NAME)/scripts dist/$(DIST_NAME)/docs
	cp $(DLL_TARGET) dist/$(DIST_NAME)/plugins/aot3_linux_port.dll
	cp plugins/aot3_linux_port.ini dist/$(DIST_NAME)/plugins/aot3_linux_port.ini
	cp $(DAEMON_TARGET) dist/$(DIST_NAME)/bin/aot3-io-daemon
	cp aot3-native.sh dist/$(DIST_NAME)/aot3-native.sh
	cp scripts/*.sh dist/$(DIST_NAME)/scripts/
	cp docs/*.md dist/$(DIST_NAME)/docs/
	cp README.md dist/$(DIST_NAME)/README.md
	cp LICENSE dist/$(DIST_NAME)/LICENSE
	chmod +x dist/$(DIST_NAME)/aot3-native.sh dist/$(DIST_NAME)/bin/aot3-io-daemon dist/$(DIST_NAME)/scripts/*.sh
	tar -C dist -czf dist/$(DIST_NAME).tar.gz $(DIST_NAME)
	@if command -v zip >/dev/null 2>&1; then \
		(cd dist && zip -qr $(DIST_NAME).zip $(DIST_NAME)); \
	elif command -v python3 >/dev/null 2>&1; then \
		python3 -c 'import os, shutil; shutil.make_archive("dist/$(DIST_NAME)", "zip", "dist", "$(DIST_NAME)")'; \
	fi
	@rm -rf dist/$(WIN_DIST)
	@mkdir -p dist/$(WIN_DIST)/plugins
	cp $(DLL_TARGET) dist/$(WIN_DIST)/plugins/aot3_linux_port.dll
	cp plugins/aot3_linux_port.ini dist/$(WIN_DIST)/plugins/aot3_linux_port.ini
	cp docs/README-Windows.txt dist/$(WIN_DIST)/README-Windows.txt
	cp LICENSE dist/$(WIN_DIST)/LICENSE
	@if command -v zip >/dev/null 2>&1; then \
		(cd dist && zip -qr $(WIN_DIST).zip $(WIN_DIST)); \
	elif command -v python3 >/dev/null 2>&1; then \
		python3 -c 'import os, shutil; shutil.make_archive("dist/$(WIN_DIST)", "zip", "dist", "$(WIN_DIST)")'; \
	fi
	(cd dist && sha256sum $(DIST_NAME).tar.gz $(DIST_NAME).zip $(WIN_DIST).zip $(DIST_NAME)/plugins/aot3_linux_port.dll $(DIST_NAME)/bin/aot3-io-daemon > SHA256SUMS.txt)
	@echo "Release bundles created: dist/$(DIST_NAME).tar.gz, dist/$(DIST_NAME).zip, dist/$(WIN_DIST).zip"

clean:
	rm -rf build dist
