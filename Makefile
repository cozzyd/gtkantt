CC      ?= cc
PKGS     = gtk4
VERSION ?= 0.1.0

# Directory added to the icon search path at runtime. For an in-tree build this
# points at the bundled assets so the icon shows without installing; packagers
# override it to the system icon dir (e.g. ICON_PATH=/usr/share/icons).
ICON_PATH ?= $(CURDIR)/assets/icons

CFLAGS  += -Wall -Wextra -O2 $(shell pkg-config --cflags $(PKGS)) -g
CFLAGS  += -DGTKANTT_ICON_PATH=\"$(ICON_PATH)\"
LDFLAGS += $(shell pkg-config --libs $(PKGS)) -lm

BIN  = gtkantt
SRC  = src/main.c

PREFIX  ?= /usr/local
DESTDIR ?=
APPID    = net.cozzyd.Gtkantt

$(BIN): $(SRC)  Makefile
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS)

run: $(BIN)
	./$(BIN)

install: $(BIN)
	install -Dm755 $(BIN) $(DESTDIR)$(PREFIX)/bin/$(BIN)
	install -Dm644 assets/icons/hicolor/scalable/apps/$(APPID).svg \
	  $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/$(APPID).svg
	install -Dm644 assets/icons/hicolor/48x48/apps/$(APPID).png \
	  $(DESTDIR)$(PREFIX)/share/icons/hicolor/48x48/apps/$(APPID).png
	install -Dm644 assets/$(APPID).desktop \
	  $(DESTDIR)$(PREFIX)/share/applications/$(APPID).desktop
	install -Dm644 assets/gtkantt.1 $(DESTDIR)$(PREFIX)/share/man/man1/gtkantt.1
	-gtk-update-icon-cache -qtf $(DESTDIR)$(PREFIX)/share/icons/hicolor 2>/dev/null || true

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(BIN)
	rm -f $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/$(APPID).svg
	rm -f $(DESTDIR)$(PREFIX)/share/icons/hicolor/48x48/apps/$(APPID).png
	rm -f $(DESTDIR)$(PREFIX)/share/applications/$(APPID).desktop
	rm -f $(DESTDIR)$(PREFIX)/share/man/man1/gtkantt.1

dist: clean
	tar --transform 's,^,$(BIN)-$(VERSION)/,' -czf $(BIN)-$(VERSION).tar.gz \
	  src Makefile README.md LICENSE assets debian gtkantt.spec

clean:
	rm -f $(BIN)

.PHONY: run install uninstall dist clean
