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
	install -Dm644 assets/$(APPID).metainfo.xml \
	  $(DESTDIR)$(PREFIX)/share/metainfo/$(APPID).metainfo.xml
	-gtk-update-icon-cache -qtf $(DESTDIR)$(PREFIX)/share/icons/hicolor 2>/dev/null || true

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(BIN)
	rm -f $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/$(APPID).svg
	rm -f $(DESTDIR)$(PREFIX)/share/icons/hicolor/48x48/apps/$(APPID).png
	rm -f $(DESTDIR)$(PREFIX)/share/applications/$(APPID).desktop
	rm -f $(DESTDIR)$(PREFIX)/share/man/man1/gtkantt.1
	rm -f $(DESTDIR)$(PREFIX)/share/metainfo/$(APPID).metainfo.xml

dist:
	tar --transform 's,^,$(BIN)-$(VERSION)/,' -czf $(BIN)-$(VERSION).tar.gz \
	  src Makefile README.md LICENSE assets debian gtkantt.spec $(APPID).yaml

# Build a binary + source RPM into a self-contained build/rpm tree
# (does not touch ~/rpmbuild). Needs: rpm-build and the build deps from the spec.
RPMTOP = $(CURDIR)/build/rpm

rpm: dist
	mkdir -p $(RPMTOP)/SOURCES $(RPMTOP)/SPECS
	cp $(BIN)-$(VERSION).tar.gz $(RPMTOP)/SOURCES/
	cp $(BIN).spec $(RPMTOP)/SPECS/
	rpmbuild --define "_topdir $(RPMTOP)" -ba $(RPMTOP)/SPECS/$(BIN).spec
	@echo "RPMs:"; find $(RPMTOP)/RPMS $(RPMTOP)/SRPMS -name '*.rpm'

# Build a .deb (Debian/Ubuntu only; needs dpkg-dev + debhelper). dpkg-buildpackage
# drops its artifacts in the parent dir; collect them under build/deb.
deb:
	dpkg-buildpackage -b -us -uc
	mkdir -p build/deb
	-mv ../$(BIN)*_$(VERSION)_* build/deb/ 2>/dev/null
	@echo "debs:"; find build/deb -name '*.deb' -o -name '*.ddeb'

# Build the Flatpak against whatever org.gnome.{Platform,Sdk}//49 is installed
# (system or user), export it to a local repo, then install to the user scope
# from that repo. Building at default (system) scope finds a system SDK; the
# local --no-gpg-verify repo avoids needing the SDK in user scope or any remote
# signatures. Needs flatpak-builder and the GNOME 49 runtime + SDK installed.
FLATPAK_REPO = build/flatpak-repo
flatpak: dist
	flatpak-builder --force-clean --repo=$(FLATPAK_REPO) \
	  --state-dir=build/.flatpak-builder build/flatpak-build $(APPID).yaml
	flatpak --user remote-add --no-gpg-verify --if-not-exists \
	  gtkantt-local $(CURDIR)/$(FLATPAK_REPO)
	flatpak --user install -y gtkantt-local $(APPID) || flatpak --user update -y $(APPID)
	@echo "Installed $(APPID) (user scope). Run:  flatpak run $(APPID)"

clean:
	rm -rf $(BIN) build $(BIN)-$(VERSION).tar.gz

.PHONY: run install uninstall dist rpm deb flatpak clean
