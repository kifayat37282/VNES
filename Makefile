CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra
LDLIBS  ?= -pthread -ldl

vnes: vnes.c
	$(CC) $(CFLAGS) -o $@ vnes.c $(LDLIBS)

test: vnes
	python3 tests/vnes_test.py $(ROM) ./vnes
	@if [ -n "$(NESPC)" ]; then python3 tests/nespc_test.py ./vnes; fi
	python3 tests/audio_sram_test.py $(ROM) ./vnes
	@if [ -n "$(ROM2)" ]; then python3 tests/zelda2_sram_test.py $(ROM2) ./vnes; fi
	@if [ -n "$(MAPPERS)" ]; then python3 tests/mapper_test.py ./vnes; fi
	@if [ -n "$(MMC5)" ]; then python3 tests/mmc5_test.py ./vnes; fi
	@if [ -n "$(PAL)" ]; then python3 tests/pal_test.py ./vnes; fi
	@if [ -n "$(PAL)" ] && [ -n "$(ZAPROM)" ]; then python3 tests/zapper_test.py $(ZAPROM) ./vnes /tmp/vnes-zapper-pal pal; fi
	@if [ -n "$(ZAPROM)" ]; then python3 tests/zapper_test.py $(ZAPROM) ./vnes; fi
	@if [ -n "$(GBBIOS)" ] && [ -n "$(GBBIOS0)" ]; then python3 tests/gb_test.py $(GBBIOS) $(GBBIOS0) ./vnes $(GBROM); fi
	@if [ -n "$(GBABIOS)" ]; then python3 tests/gba_test.py $(GBABIOS) ./vnes; fi

clean:
	rm -f vnes
.PHONY: test clean
