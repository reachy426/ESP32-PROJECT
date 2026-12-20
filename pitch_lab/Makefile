CFLAGS ?= -O3
CFLAGS += -std=c11 -Wall -Wextra
CPPFLAGS += -D_DARWIN_C_SOURCE $(shell pkg-config --cflags sndfile)
LDLIBS += $(shell pkg-config --libs sndfile) -framework Accelerate
PLOT_LIBS = -framework CoreFoundation -framework CoreGraphics -framework CoreText -framework ImageIO

.PHONY: all run clean
all: run_lab make_test_audio

run_lab: run_lab.c audio.c detect.c shift.c timbre.c plots.c lab.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(filter %.c,$^) -o $@ $(LDLIBS) $(PLOT_LIBS)

make_test_audio: make_test_audio.c audio.c lab.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(filter %.c,$^) -o $@ $(LDLIBS)

run: run_lab
	./run_lab

clean:
	rm -f run_lab make_test_audio
