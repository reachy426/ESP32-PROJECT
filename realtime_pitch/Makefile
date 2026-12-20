include ../hardware_selftest/Makefile

.PHONY: monitor
monitor: .pio/PitchMonitor
	exec $< "$(PORT)"

.pio/PitchMonitor: monitor.m Diagnostics.m Diagnostics.h Music.m Music.h src/wire.h Makefile
	mkdir -p $(@D)
	$(CC) -fobjc-arc -O2 -Wall -Wextra $(filter %.m,$^) -framework Cocoa -framework CoreAudio \
		$$(pkg-config --cflags --libs portaudio-2.0) -lz -o $@
