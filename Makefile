CFLAGS  ?= -O2 -Wall -Wextra
CFLAGS  += $(shell pkg-config --cflags libpipewire-0.3)
LDLIBS  := $(shell pkg-config --libs libpipewire-0.3)

audio-capture: audio-capture.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f audio-capture

.PHONY: clean
