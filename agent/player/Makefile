# pindi-player: install.sh builds it the same way (one gcc call); this is for working on it.
#   make            build ./pindi-player
#   make NDI=dir    NDI SDK headers somewhere other than /usr/local/include/ndi
#   make clean
CC ?= gcc
NDI ?= /usr/local/include/ndi
HARDEN = -D_FORTIFY_SOURCE=2 -fstack-protector-strong -Wformat -Werror=format-security
CFLAGS ?= -O2 -Wall
CFLAGS += $(HARDEN) -pthread -I$(NDI) $(shell pkg-config --cflags libdrm freetype2)
LDFLAGS += -pthread -Wl,-z,relro,-z,now
LDLIBS = $(shell pkg-config --libs libdrm freetype2) -ljpeg -lasound -lm -ldl

SRCS = $(wildcard *.c)
OBJS = $(SRCS:.c=.o)

pindi-player: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# Each object depends on the headers it includes (gcc -MMD).
CFLAGS += -MMD -MP
-include $(OBJS:.o=.d)

clean:
	rm -f pindi-player *.o *.d

.PHONY: clean
