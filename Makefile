# `make` builds a host binary for the tests; `make arm` cross-builds the static
# binary for the MiSTer inside a container that has the Arm GNU toolchain.
CFLAGS  ?= -O2 -Wall -Wextra
CROSS   ?= arm-unknown-linux-gnueabihf
ARM_IMAGE ?= mister-gui-armbuild

all: build/fbvnc

build/fbvnc: fbvnc.c
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $<

# Run inside the container (or with the cross toolchain on PATH).
build/fbvnc.arm: fbvnc.c
	@mkdir -p build
	$(CROSS)-gcc $(CFLAGS) -mcpu=cortex-a9 -mfpu=neon -static -o $@ $<
	$(CROSS)-strip $@

arm:
	docker run --rm -u $$(id -u):$$(id -g) -v $(CURDIR):/src -w /src $(ARM_IMAGE) make build/fbvnc.arm

test: build/fbvnc
	python3 tests/test_fbvnc.py

clean:
	rm -rf build

.PHONY: all arm test clean
