include ../hardware_selftest/Makefile

.PHONY: play
play: .pio/play
	exec $< "$(PORT)"

.pio/play: play.c Makefile
	mkdir -p $(@D)
	$(CC) -std=c11 -D_DARWIN_C_SOURCE -O3 -Wall -Wextra $(CPPFLAGS) $(CFLAGS) $< -o $@ \
		$(LDFLAGS) $$(pkg-config --cflags --libs portaudio-2.0 soxr) -lz
