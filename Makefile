# bambu-panel — Bambu Lab A1 mini LVGL panel for Linux fbdev (LVGL v8.3)
#
# Board build (BeagleBone White, Debian buster):   make && sudo make install
# Dev-machine self-test without the optional libs:  make && ./bambu-panel --selftest
#
CC       ?= gcc
PREFIX   ?= /usr/local
LVGL_DIR ?= lvgl
LVGL_TAG ?= v8.3.11
BUILD    := build
BIN      := bambu-panel
CAL_BIN  := touch-calibrate

# Optional libraries: missing ones only disable the matching feature.
# cJSON has no .pc file on Debian buster, so it is linked by name.
# libdbus + freetype are needed for the WiFi page and the CJK font.
HAVE_MQTT := $(shell pkg-config --exists libmosquitto 2>/dev/null && echo 1)
HAVE_FTP  := $(shell pkg-config --exists libcurl libzip libpng 2>/dev/null && echo 1)
HAVE_DBUS := $(shell pkg-config --exists dbus-1 2>/dev/null && echo 1)
HAVE_MQTT := $(if $(HAVE_MQTT),$(HAVE_MQTT),0)
HAVE_FTP  := $(if $(HAVE_FTP),$(HAVE_FTP),0)
HAVE_DBUS := $(if $(HAVE_DBUS),$(HAVE_DBUS),0)

PKG_DEPS :=
ifeq ($(HAVE_MQTT),1)
PKG_DEPS += libmosquitto
endif
ifeq ($(HAVE_FTP),1)
PKG_DEPS += libcurl libzip libpng
endif
ifeq ($(HAVE_DBUS),1)
PKG_DEPS += dbus-1 freetype2
endif

INCLUDES := -I. -Isrc -I$(LVGL_DIR) -DLV_CONF_INCLUDE_SIMPLE
# Application code: strict warnings. LVGL (third-party): plain -O2 only.
CFLAGS      := -std=gnu11 -O2 -Wall -Wextra -Wshadow -Wundef -Wmissing-prototypes
CFLAGS      += -DHAVE_MQTT=$(HAVE_MQTT) -DHAVE_FTP=$(HAVE_FTP) -DHAVE_DBUS=$(HAVE_DBUS)
CFLAGS      += $(shell pkg-config --cflags $(PKG_DEPS) 2>/dev/null)
LVGL_CFLAGS := -std=gnu11 -O2 $(shell pkg-config --cflags freetype2 2>/dev/null)
LDLIBS      := -lpthread -lm -lcjson
LDLIBS      += $(shell pkg-config --libs $(PKG_DEPS) 2>/dev/null)

LV_HDRS  := lv_conf.h $(LVGL_DIR)/lvgl.h $(shell find $(LVGL_DIR)/src -name '*.h' 2>/dev/null)
LV_SRCS  := $(shell find $(LVGL_DIR)/src -name '*.c' 2>/dev/null)
LV_OBJS  := $(patsubst $(LVGL_DIR)/%.c,$(BUILD)/lvgl/%.o,$(LV_SRCS))
# ts_calibrate.c has its own main(): built into touch-calibrate only.
APP_SRCS := $(filter-out src/ts_calibrate.c,$(wildcard src/*.c))
APP_OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(APP_SRCS))
CAL_OBJS := $(BUILD)/ts_calibrate.o $(BUILD)/touch_ft5x06.o $(BUILD)/log.o
APP_HDRS := $(wildcard src/*.h) lv_conf.h

all:
	@if [ ! -f $(LVGL_DIR)/lvgl.h ]; then $(MAKE) --no-print-directory fetch; fi
	@$(MAKE) --no-print-directory $(BIN) $(CAL_BIN)
	@echo "built $(BIN) + $(CAL_BIN)  (HAVE_MQTT=$(HAVE_MQTT) HAVE_FTP=$(HAVE_FTP))"

$(BIN): $(LV_OBJS) $(APP_OBJS)
	$(CC) -o $@ $^ $(LDLIBS)

# no LVGL / no printer libs needed, but sqrt() for the error metric
$(CAL_BIN): $(CAL_OBJS)
	$(CC) -o $@ $^ -lm

$(BUILD)/lvgl/%.o: $(LVGL_DIR)/%.c $(LV_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(LVGL_CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD)/%.o: src/%.c $(APP_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

# LVGL sources (src/ + lvgl.h only; ~16 MB). The tarball is fetched from GitHub once.
fetch:
	rm -rf $(BUILD)/lvgl-x $(LVGL_DIR)
	mkdir -p $(BUILD)/lvgl-x $(LVGL_DIR)
	curl -sSL -o $(BUILD)/lvgl.tgz https://codeload.github.com/lvgl/lvgl/tar.gz/refs/tags/$(LVGL_TAG)
	tar xzf $(BUILD)/lvgl.tgz -C $(BUILD)/lvgl-x
	cp -r $(BUILD)/lvgl-x/lvgl-$(patsubst v%,%,$(LVGL_TAG))/src \
	      $(BUILD)/lvgl-x/lvgl-$(patsubst v%,%,$(LVGL_TAG))/lvgl.h \
	      $(BUILD)/lvgl-x/lvgl-$(patsubst v%,%,$(LVGL_TAG))/lv_conf_template.h $(LVGL_DIR)/
	rm -rf $(BUILD)/lvgl-x $(BUILD)/lvgl.tgz

install: $(BIN) $(CAL_BIN)
	install -D -m 755 $(BIN) $(DESTDIR)$(PREFIX)/bin/$(BIN)
	install -D -m 755 $(CAL_BIN) $(DESTDIR)$(PREFIX)/bin/$(CAL_BIN)
	install -D -m 644 bambu-panel.service $(DESTDIR)/etc/systemd/system/bambu-panel.service
	@if [ ! -e $(DESTDIR)/etc/bambu-panel/config.ini ]; then \
		install -D -m 600 config.example.ini $(DESTDIR)/etc/bambu-panel/config.ini; \
		echo "created /etc/bambu-panel/config.ini — edit printer_ip / printer_sn / access_code"; \
	fi
	@echo "enable with: sudo systemctl daemon-reload && sudo systemctl enable --now bambu-panel"

clean:
	rm -rf $(BUILD) $(BIN)

.PHONY: all fetch install clean
