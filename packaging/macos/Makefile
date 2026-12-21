ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../..)
PACKAGE := $(ROOT)/packaging/macos/package.sh
TESTS := $(ROOT)/tests/packaging/run.sh
DIST ?= $(ROOT)/dist
FLAGS := $(if $(filter 1 true yes,$(VERBOSE)),--verbose) $(ARGS)

.DEFAULT_GOAL := all
.PHONY: all app test clean

all:
	@"$(PACKAGE)" --mode all --dist "$(DIST)" $(FLAGS)

app:
	@"$(PACKAGE)" --mode app --dist "$(DIST)" $(FLAGS)

test:
	@"$(TESTS)" $(FLAGS)

clean:
	rm -rf "$(DIST)/Scry.app"
	rm -f "$(DIST)"/Scry-*.dmg "$(DIST)"/Scry-*.pkg "$(DIST)/SHA256SUMS.txt"
	if [ -d "$(DIST)" ]; then rmdir "$(DIST)" 2>/dev/null || true; fi
