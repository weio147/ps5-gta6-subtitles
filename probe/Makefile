# GameSub audio probe (PS5 payload).
#
#   make                      dist/gamesub-audio-probe.elf   (needs PS5_PAYLOAD_SDK)
#   make send PS5_HOST=<ip>   build and send it to the ELF loader on port 9021
#
# On Windows without make/WSL use build.ps1 (same sources and flags).

ELF   := dist/gamesub-audio-probe.elf
BUILD := build/ps5

SRCS := src/main.c src/avcap2_probe.c src/sysmon.c src/creds.c src/util.c src/log.c src/notify.c

PS5_HOST ?= ps5
PS5_PORT ?= 9021

.PHONY: all send clean
all: $(ELF)

ifdef PS5_PAYLOAD_SDK
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
endif

CFLAGS := -std=c11 -Wall -Wextra -O2 -Isrc

OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(SRCS))

$(ELF): $(OBJS)
ifndef PS5_PAYLOAD_SDK
	$(error PS5_PAYLOAD_SDK is undefined)
endif
	@mkdir -p dist
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)
	PATH=$(PS5_PAYLOAD_SDK)/bin:$$PATH sh check_imports.sh $@ imports-allow.txt || { rm -f $@; exit 1; }

$(BUILD)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

send: $(ELF)
	$(PS5_PAYLOAD_SDK)/bin/prospero-deploy -h $(PS5_HOST) -p $(PS5_PORT) $(ELF)

clean:
	rm -rf build dist
