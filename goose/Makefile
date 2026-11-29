# ccomp in Goose: the compositor's logic in ccomp.goose, its C plumbing in native.c (named in ccomp.build)
GOOSE  ?= $(HOME)/.repos/goose/build/goose
PREFIX ?= $(HOME)/.local
SPV     = ../shaders/win.vert.spv ../shaders/win.frag.spv ../shaders/blur.frag.spv ../shaders/glass.frag.spv \
          ../shaders/bloom.frag.spv ../shaders/eink.comp.spv

all: ccomp

# shaders compiled to SPIR-V, which ccomp.goose embeds with embed_file
../shaders/%.spv: ../shaders/%
	glslc -O -o $@ $<

ccomp: ccomp.goose config.goose native.c ccomp.build $(SPV)
	$(GOOSE) build ccomp.goose -o $@

check: $(SPV)
	$(GOOSE) check ccomp.goose

install: ccomp
	install -Dm755 ccomp $(DESTDIR)$(PREFIX)/bin/ccomp

clean:
	rm -f ccomp $(SPV)

.PHONY: all check install clean
