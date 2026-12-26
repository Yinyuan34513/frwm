CC      ?= gcc
CFLAGS  ?= -O2
CFLAGS  += -Wall -Wextra -std=c11 -g
LDLIBS   = -lX11

TARGET        = frwm
STATIC_TARGET = frwm-static

X11_STATIC_LIBS = $(shell pkg-config --static --libs x11 2>/dev/null || echo -lX11)

.PHONY: all static test clean

all: $(TARGET)

$(TARGET): main.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

$(STATIC_TARGET): main.c
	$(CC) $(CFLAGS) -static -o $@ $< $(X11_STATIC_LIBS) || \
	    { echo "error: build failed, need X11 static lib."; \
	      rm -f $@; exit 1; }

static: $(STATIC_TARGET)

test: $(TARGET)
	./tests/selftest.sh

clean:
	rm -f $(TARGET) $(STATIC_TARGET) tests/fclient
