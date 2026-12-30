# SPDX-License-Identifier: LGPL-3.0-or-later
# Copyright (C) 2026 Dénes Tornyi
#
#   make          Build and test-sign the driver and its tools into dist/ (BUILD_TYPE=Debug)
#
#   make clean    Remove build/ and dist/

SHELL := bash
.SHELLFLAGS := -euo pipefail -c
.ONESHELL:
.SILENT:

BUILD_TYPE ?= Release
BUILD := build/$(BUILD_TYPE)
CERT := build/test-signing

# The driver is compiled with Clang (see src/cmake/clang-mingw64.cmake), and everything else with GCC.
# src/mingw-compat.h adds things that are missing from the compilers of some distributions.
FLAGS := -idirafter /usr/x86_64-w64-mingw32/include/ddk -include $(CURDIR)/src/mingw-compat.h

.PHONY: all clean

all:
	[ -f src/zstd/lib/zstd.h ] && [ -f src/zlib/zlib.h ] || {
		echo "The sources of zstd or zlib are missing: git submodule update --init" >&2; exit 1; }
	cmake -G Ninja -S src -B $(BUILD)/tools -DCMAKE_BUILD_TYPE=$(BUILD_TYPE) -DWITH_TEST=ON \
		-DCMAKE_SYSTEM_NAME=Windows -DCMAKE_SYSTEM_PROCESSOR=x86_64 -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc \
		-DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++ -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres \
		-DCMAKE_C_FLAGS="$(FLAGS)" -DCMAKE_CXX_FLAGS="$(FLAGS)" >/dev/null
	cmake --build $(BUILD)/tools --target shellbtrfs ubtrfs mkbtrfs btrfs-cli test
	cmake -G Ninja -S src -B $(BUILD)/driver -DCMAKE_BUILD_TYPE=$(BUILD_TYPE) \
		-DCMAKE_TOOLCHAIN_FILE=$(CURDIR)/src/cmake/clang-mingw64.cmake \
		-DCMAKE_C_FLAGS="$(FLAGS) -fms-extensions -mllvm -trap-unreachable -Xclang -fasync-exceptions" \
		-DCMAKE_CXX_FLAGS="$(FLAGS)" >/dev/null
	cmake --build $(BUILD)/driver --target btrfs
	# Windows loads a test-signed driver with test signing on (bcdedit /set testsigning on)
	[ -f $(CERT).key ] || openssl req -x509 -newkey rsa:2048 -nodes -keyout $(CERT).key -out $(CERT).crt \
		-days 3650 -subj "/CN=WinBtrfs Test Signing" -addext basicConstraints=critical,CA:FALSE \
		-addext keyUsage=critical,digitalSignature -addext extendedKeyUsage=codeSigning >/dev/null 2>&1
	mkdir -p dist
	for f in driver/btrfs.sys tools/shellbtrfs.dll tools/ubtrfs.dll tools/mkbtrfs.exe tools/btrfs.exe; do
		osslsigncode sign -certs $(CERT).crt -key $(CERT).key -n WinBtrfs -h sha256 -ph \
			-in $(BUILD)/$$f -out $(BUILD)/signed.tmp >/dev/null
		mv -f $(BUILD)/signed.tmp dist/$${f#*/}
	done
	cp src/btrfs.inf src/btrfs-vol.inf scripts/install.bat scripts/uninstall.bat dist/
	cd dist && sha256sum btrfs.sys btrfs.exe mkbtrfs.exe shellbtrfs.dll ubtrfs.dll btrfs.inf btrfs-vol.inf install.bat uninstall.bat

clean:
	rm -rf build dist
