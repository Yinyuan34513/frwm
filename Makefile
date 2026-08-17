CC      ?= gcc
CFLAGS  ?= -O2
CFLAGS  += -Wall -Wextra -std=c11 -g
LDLIBS   = -lX11

TARGET        = rwm
STATIC_TARGET = rwm-static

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
	@command -v Xephyr >/dev/null 2>&1 || { echo "error: Xephyr not found"; exit 1; }
	@command -v xterm >/dev/null 2>&1 || { echo "error: xterm not found"; exit 1; }
	@Xephyr :1 -screen 800x600 & \
	XPID=$$!; \
	trap 'kill $$XPID 2>/dev/null' INT TERM EXIT; \
	sleep 1; \
	kill -0 $$XPID 2>/dev/null || { echo "error: Xephyr start failed (DISPLAY :1 may be in use)"; exit 1; }; \
	DISPLAY=:1 xterm -e sh -c "echo 'Alt+LeftDrag=move  Alt+RightDrag=resize  Alt+Tab=toggle focus  Alt+F4/Q=close'; exec bash" & \
	DISPLAY=:1 xterm & \
	DISPLAY=:1 ./$(TARGET)

clean:
	rm -f $(TARGET) $(STATIC_TARGET)
