PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk
PS5_CC := $(PS5_PAYLOAD_SDK)/bin/prospero-clang
PS5_INCDIR := $(PS5_PAYLOAD_SDK)/target/include
PS5_LIBDIR := $(PS5_PAYLOAD_SDK)/target/lib
CFLAGS := -O2 -Wall -Wextra -std=gnu11 -D_BSD_SOURCE -I$(PS5_INCDIR) -Isrc
LIBS := -lkernel_sys -lkernel -lSceSystemService -lSceUserService
ELF := ps5-ptm-logger.elf

.PHONY: all clean host-test
all: $(ELF)

src/dashboard.h: src/dashboard.html tools/embed_dashboard.py
	python3 tools/embed_dashboard.py

$(ELF): src/main.c src/dashboard.h
	@test -x "$(PS5_CC)" || { echo "Missing PS5 SDK compiler: $(PS5_CC)"; exit 1; }
	$(PS5_CC) $(CFLAGS) -L$(PS5_LIBDIR) -o $@ src/main.c $(LIBS)
	@file $@

host-test: src/dashboard.h
	bash tests/run_host_test.sh

clean:
	rm -f $(ELF) tests/ptm-host-test
