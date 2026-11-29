CC      ?= cc
# snprintf is used to cut text to size on purpose, so truncation warnings are noise here
CFLAGS  ?= -O2 -Wall -Wextra -Wno-format-truncation
LDFLAGS ?= -s
LDLIBS  = -lm -lvulkan -lxcb -lxcb-composite -lxcb-damage -lxcb-xfixes -lxcb-shape -lxcb-dri3 -lxcb-sync
PREFIX  ?= $(HOME)/.local

all: ccomp

config.h:
	cp config.def.h $@

# shaders compiled to SPIR-V and included as C arrays
shaders/%.inc: shaders/%
	glslc -O -mfmt=c -o $@ $<

ccomp: ccomp.c config.h shaders/win.vert.inc shaders/win.frag.inc shaders/blur.frag.inc shaders/glass.frag.inc shaders/bloom.frag.inc shaders/eink.comp.inc
	$(CC) -std=gnu11 $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

install: ccomp
	install -Dm755 ccomp $(DESTDIR)$(PREFIX)/bin/ccomp

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/ccomp

clean:
	rm -f ccomp shaders/*.inc

.PHONY: all install uninstall clean
