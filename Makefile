CC ?= cc
CXX ?= c++
PKG_CONFIG ?= pkg-config
CXXFLAGS ?= -O2
CXXFLAGS += -std=c++17 -Wall -Wextra -fPIC
CFLAGS ?= -O2
CFLAGS += -std=gnu11 -Wall -Wextra -Wformat=2
JSON_C_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags json-c)
JSON_C_LIBS ?= $(shell $(PKG_CONFIG) --libs json-c)
LIVE_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags libevent libcurl)
LIVE_LIBS ?= $(shell $(PKG_CONFIG) --libs libevent libcurl)
TRAY_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags gio-2.0)
TRAY_LIBS ?= $(shell $(PKG_CONFIG) --libs gio-2.0)
VIEWER_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags Qt6Widgets)
VIEWER_LIBS ?= $(shell $(PKG_CONFIG) --libs Qt6Widgets)
SWATCH_VERSION := $(shell sed -n '1s/^# Swatch //p' doc/README.md)
DEB_VERSION ?= $(SWATCH_VERSION)-1

ifeq ($(origin JSON_C_LIBS),file)
CORE_PC += json-c
endif
ifeq ($(origin LIVE_LIBS),file)
CORE_PC += libevent libcurl
endif
ifeq ($(origin TRAY_LIBS),file)
CORE_PC += gio-2.0
endif
ifeq ($(origin VIEWER_LIBS),file)
VIEWER_PC = Qt6Widgets
endif

define check-pc
	@missing="$$($(PKG_CONFIG) --print-errors --exists $(1) 2>&1)" || { \
		printf '%s\n' "$$missing" '' 'Установи пакеты для сборки (Debian/Ubuntu):' \
		'  sudo apt install build-essential pkg-config libjson-c-dev libevent-dev libcurl4-openssl-dev libglib2.0-dev qt6-base-dev' >&2; \
		exit 1; \
	}
endef

SOURCES := src/swatch.c src/history.c src/tray.c src/live.c src/lightning.c
HEADERS := src/history.h src/tray.h src/live.h src/lightning.h src/lightningcss.h
LIGHTNING_LIB := build/lib/liblightningcss_c_bindings.so
DART_SASS := build/dart-sass/sass build/dart-sass/src/dart build/dart-sass/src/sass.snapshot
ASSETS := build/projects.json build/swatch.default.json $(patsubst src/%,build/%,$(wildcard src/icons/*.svg src/icons/16/*.svg src/browser/*/manifest.json))
BROWSER_SCRIPTS := $(foreach browser,firefox chrome,$(addprefix build/browser/$(browser)/,background.js open.js))
LEGACY_ICONS := $(addprefix build/icons/,swatch.png swatch-s.png swatch.argb swatch-s.argb play.png stop.png globe.png log.png ok.png refresh.png configure.png application-exit.png application-exit.svg data-information.png data-error.png)

.PHONY: all swatch deb clean remove-legacy-icons
all: swatch

deb: all
	./src/package-deb.sh "$(DEB_VERSION)"

swatch: build/swatch remove-legacy-icons

remove-legacy-icons:
	$(RM) $(LEGACY_ICONS)

build/swatch: $(SOURCES) $(HEADERS) $(LIGHTNING_LIB) Makefile doc/README.md | $(DART_SASS) $(ASSETS) $(BROWSER_SCRIPTS) build/swatch-log
ifdef CORE_PC
	$(call check-pc,$(CORE_PC))
endif
	$(CC) $(CPPFLAGS) -DSWATCH_VERSION='"$(SWATCH_VERSION)"' $(CFLAGS) $(JSON_C_CFLAGS) $(LIVE_CFLAGS) $(TRAY_CFLAGS) -pthread $(LDFLAGS) -o $@ $(SOURCES) $(JSON_C_LIBS) $(LIVE_LIBS) $(TRAY_LIBS) -Lbuild/lib -llightningcss_c_bindings -Wl,-rpath,'$$ORIGIN/lib' $(LDLIBS)

build/swatch-log: src/log_viewer.cpp Makefile
ifdef VIEWER_PC
	$(call check-pc,$(VIEWER_PC))
endif
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(VIEWER_CFLAGS) $(LDFLAGS) -o $@ $< $(VIEWER_LIBS) $(LDLIBS)

$(DART_SASS) $(LIGHTNING_LIB): build/%: src/vendor/%
	mkdir -p $(@D)
	cp -p $< $@

$(ASSETS): build/%: src/% Makefile
	mkdir -p $(@D)
	cp -p $< $@

$(BROWSER_SCRIPTS): build/browser/%.js: Makefile
	mkdir -p $(@D)
	cp -p src/browser/$(@F) $@

build/browser/firefox/background.js build/browser/chrome/background.js: src/browser/background.js
build/browser/firefox/open.js build/browser/chrome/open.js: src/browser/open.js

clean:
	$(RM) -r build
