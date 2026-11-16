# Static builds with zig cc: the Mango (MT7628, MIPS 24KEc, little endian, no FPU)
# and the local machine for tests.  `make ZIG=/path/to/zig` if zig is not on PATH.
ZIG ?= zig
CFLAGS = -O2 -Wall -Wextra -std=c11
SRC = mango-remote.c wspr.c
MIPS = -target mipsel-linux-musleabi -mcpu=mips32r2 -static -s
HOST = -target x86_64-linux-musl -static

all: mango-remote-mipsel mango-remote mango-remote-mqtt-mipsel mango-remote-mqtt

mango-remote-mipsel: $(SRC) wspr.h
	$(ZIG) cc $(MIPS) $(CFLAGS) -o $@ $(SRC) -lpthread -lm

mango-remote: $(SRC) wspr.h
	$(ZIG) cc $(HOST) $(CFLAGS) -o $@ $(SRC) -lpthread -lm

mango-remote-mqtt-mipsel: mango-remote-mqtt.c
	$(ZIG) cc $(MIPS) $(CFLAGS) -o $@ mango-remote-mqtt.c

mango-remote-mqtt: mango-remote-mqtt.c
	$(ZIG) cc $(HOST) $(CFLAGS) -o $@ mango-remote-mqtt.c

clean:
	rm -f mango-remote mango-remote-mipsel mango-remote-mqtt mango-remote-mqtt-mipsel

.PHONY: all clean
