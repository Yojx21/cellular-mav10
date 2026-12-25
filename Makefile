CC ?= cc
CFLAGS ?= -O2
ALL_CFLAGS = -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra $(CFLAGS)
LDFLAGS ?=
PREFIX ?= /usr
BINDIR ?= $(PREFIX)/bin
UNITDIR ?= $(PREFIX)/lib/systemd/system
UDEVDIR ?= $(PREFIX)/lib/udev/rules.d

SRCS = src/main.c src/apfs_ro.c src/sahara.c src/qmi.c src/rmnet_nl.c
OBJS = $(SRCS:.c=.o)
TARGET = cellular-mav10

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(ALL_CFLAGS) -o $@ $(OBJS) $(LDFLAGS)

src/%.o: src/%.c
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

check: $(TARGET)
	./$(TARGET) --selftest

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)
	install -Dm644 systemd/cellular-mav10.service $(DESTDIR)$(UNITDIR)/cellular-mav10.service
	install -Dm644 etc/udev/rules.d/99-cellular-mav13.rules $(DESTDIR)$(UDEVDIR)/99-cellular-mav13.rules
	install -Dm644 LICENSE $(DESTDIR)$(PREFIX)/share/licenses/$(TARGET)/LICENSE

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all check install clean
