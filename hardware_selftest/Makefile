# ESP-IDF under PlatformIO rejects spaces in the absolute project path.
PIO := uvx --from platformio pio
PORT ?= /dev/cu.usbserial-A5069RR4

.PHONY: build upload
build upload:
	set -e; build=$$(mktemp -d /tmp/audio-selftest.XXXXXXXX); \
	trap 'rm -rf "$$build"' EXIT; \
	cp -R src CMakeLists.txt sdkconfig.defaults platformio.ini "$$build/"; \
	$(PIO) run -d "$$build" $(if $(filter upload,$@),-t upload --upload-port "$(PORT)"); \
	mkdir -p .pio/build/esp32s3; \
	cp "$$build"/.pio/build/esp32s3/*.bin .pio/build/esp32s3/
