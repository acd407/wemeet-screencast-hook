CC ?= cc

CFLAGS += -O2 -fPIC -Wall -Wextra -Wno-unused-parameter
CFLAGS += $(shell pkg-config --cflags dbus-1)

LDFLAGS += -shared
LDLIBS += -ldl
LDLIBS += $(shell pkg-config --libs dbus-1)

TARGET = libwemeet-screencast-hook.so

all: $(TARGET)

$(TARGET): wemeet_screencast_hook.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f $(TARGET)
