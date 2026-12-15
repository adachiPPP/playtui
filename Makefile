CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Werror=implicit-function-declaration
LDLIBS ?= -lm -lz -pthread
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

TARGET = playtui
SRC = playtui.c

.PHONY: all static install static-install uninstall clean

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(LDLIBS)

static:
	$(CC) $(CFLAGS) -static -o $(TARGET) $(SRC) $(LDLIBS)

install: $(TARGET)
	install -Dm755 $(TARGET) "$(DESTDIR)$(BINDIR)/$(TARGET)"

static-install: static
	install -Dm755 $(TARGET) "$(DESTDIR)$(BINDIR)/$(TARGET)"

uninstall:
	rm -f "$(DESTDIR)$(BINDIR)/$(TARGET)"

clean:
	rm -f $(TARGET)
