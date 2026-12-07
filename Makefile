CC      ?= cc
CFLAGS  ?= -std=c99 -O2 -Wall -Wextra -Werror -pedantic
PREFIX  ?= $(HOME)/.local
BINDIR  ?= $(PREFIX)/bin

.PHONY: all test test-san install install-skills install-all uninstall clean

all: agenticket

agenticket: agenticket.c
	$(CC) $(CFLAGS) -o $@ $<

test: agenticket
	./tests/test_agenticket.sh ./agenticket
	python3 ./tests/test_handoff.py ./agenticket
	python3 ./tests/test_swarm.py ./agenticket

test-san: agenticket.c
	$(CC) -std=c99 -g -O1 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined -o agenticket-san $<
	./tests/test_agenticket.sh ./agenticket-san
	python3 ./tests/test_handoff.py ./agenticket-san
	python3 ./tests/test_swarm.py ./agenticket-san
	rm -f agenticket-san

install: agenticket
	install -d "$(BINDIR)"
	install -m 0755 agenticket agenticket-swarm "$(BINDIR)/"

install-skills:
	./install-skills.sh

install-all: install install-skills

uninstall:
	rm -f "$(BINDIR)/agenticket" "$(BINDIR)/agenticket-swarm"

clean:
	rm -f agenticket agenticket-san
