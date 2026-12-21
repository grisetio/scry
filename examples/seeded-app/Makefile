ARCH := $(shell uname -m)
APPLE := env -u SDKROOT -u DEVELOPER_DIR

.PHONY: all clean test

all: build/seeded-app

build:
	mkdir -p build

build/OffMainMutator.o: Sources/OffMainMutator.m Sources/OffMainMutator.h ../../include/scry/contracts.h Makefile | build
	$(APPLE) /usr/bin/clang -fobjc-arc -O2 -Wall -Wextra -Werror -mmacosx-version-min=15.0 -c Sources/OffMainMutator.m -o build/OffMainMutator.o

build/seeded-app: $(wildcard Sources/*.swift) build/OffMainMutator.o
	$(APPLE) /usr/bin/swiftc -O -target $(ARCH)-apple-macosx15.0 -import-objc-header Sources/OffMainMutator.h Sources/*.swift build/OffMainMutator.o -framework AppKit -framework QuartzCore -framework SwiftUI -framework Foundation -o build/seeded-app
	/usr/bin/codesign --force --sign - build/seeded-app

clean:
	rm -rf build

test: all
	./build/seeded-app --list-defects >/dev/null && ./build/seeded-app --self-check --all
