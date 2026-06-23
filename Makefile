CC      ?= cc
PKGS     = gtk4
CFLAGS  += -Wall -Wextra -O2 $(shell pkg-config --cflags $(PKGS)) -g
LDFLAGS += $(shell pkg-config --libs $(PKGS)) -lm

BIN  = gtkantt
SRC  = src/main.c

$(BIN): $(SRC)  Makefile
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS)

run: $(BIN)
	./$(BIN)

clean:
	rm -f $(BIN)

.PHONY: run clean
