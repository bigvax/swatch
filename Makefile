CC ?= cc
CXX ?= c++
PKG_CONFIG ?= pkg-config
NPM ?= npm
LINUX_NODE ?=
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

SOURCES := src/swatch.c src/history.c src/tray.c src/live.c src/lightning.c src/css_format.c
HEADERS := src/php_log.h src/php_log_watch.h src/history.h src/tray.h src/live.h src/lightning.h src/lightningcss.h src/css_format.h src/settings_protocol.h
LIGHTNING_LIB := build/lib/liblightningcss_c_bindings.so
DART_SASS := build/dart-sass/sass build/dart-sass/src/dart build/dart-sass/src/sass.snapshot
ASSETS := build/projects.json build/swatch.default.json build/autoprefixer/runner.cjs build/icons/about.png build/icons/icon.png build/icons/swatch-log.png build/icons/swatch-settings.png build/icons/data-help.png build/icons/16/data-help.png build/icons/help-about.png build/icons/16/help-about.png $(patsubst src/%,build/%,$(wildcard src/icons/*.svg src/icons/16/*.svg src/icons/settings/*/*.svg src/icons/settings/*/*.png))
LEGACY_ICONS := $(addprefix build/icons/,swatch.png swatch-s.png swatch.argb swatch-s.argb play.png stop.png globe.png log.png ok.png refresh.png configure.png application-exit.png application-exit.svg data-information.png data-error.png)

.PHONY: all swatch deb tarball clean remove-legacy-icons autoprefixer-runtime linux-autoprefixer-runtime
all: swatch

deb: all linux-autoprefixer-runtime
	./src/package-deb.sh "$(DEB_VERSION)"

tarball: all linux-autoprefixer-runtime
	bash src/package-tar.sh "$(SWATCH_VERSION)"

swatch: build/swatch remove-legacy-icons

autoprefixer-runtime: build/autoprefixer/runner.cjs build/autoprefixer/modules.files

linux-autoprefixer-runtime: autoprefixer-runtime
	@test -n "$(LINUX_NODE)" && test -x "$(LINUX_NODE)/bin/node" && test -r "$(LINUX_NODE)/LICENSE" || \
	    { printf '%s\n' 'Задай LINUX_NODE с путём к распакованному Node.js Linux x64.' >&2; exit 1; }
	install -m 0755 "$(LINUX_NODE)/bin/node" build/autoprefixer/node
	install -m 0644 "$(LINUX_NODE)/LICENSE" build/autoprefixer/Node.js-LICENSE.txt

build/autoprefixer/modules.files: build/autoprefixer/node_modules/.package-lock.json
	cd build && find autoprefixer/node_modules -type f ! -name .package-lock.json | LC_ALL=C sort > autoprefixer/modules.files

build/autoprefixer/node_modules/.package-lock.json: build/autoprefixer/package.json build/autoprefixer/package-lock.json
	$(NPM) --prefix build/autoprefixer ci --omit=dev --ignore-scripts --no-audit --no-fund

remove-legacy-icons:
	$(RM) $(LEGACY_ICONS)

build/swatch: $(SOURCES) $(HEADERS) $(LIGHTNING_LIB) Makefile doc/README.md | $(DART_SASS) $(ASSETS) build/swatch-log build/swatch-settings
ifdef CORE_PC
	$(call check-pc,$(CORE_PC))
endif
	$(CC) $(CPPFLAGS) -DSWATCH_VERSION='"$(SWATCH_VERSION)"' $(CFLAGS) $(JSON_C_CFLAGS) $(LIVE_CFLAGS) $(TRAY_CFLAGS) -pthread $(LDFLAGS) -o $@ $(SOURCES) $(JSON_C_LIBS) $(LIVE_LIBS) $(TRAY_LIBS) -Lbuild/lib -llightningcss_c_bindings -Wl,-rpath,'$$ORIGIN/lib' $(LDLIBS)

build/swatch-log: src/log_viewer.cpp src/php_log.h src/log_file_reader.h src/settings_json.h Makefile | build/icons/swatch-log.svg build/icons/swatch-log.png $(patsubst src/%,build/%,$(wildcard src/icons/settings/*/document-properties.*))
ifdef VIEWER_PC
	$(call check-pc,$(VIEWER_PC) $(filter json-c,$(CORE_PC)))
endif
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(VIEWER_CFLAGS) $(JSON_C_CFLAGS) $(LDFLAGS) -o $@ $< $(VIEWER_LIBS) $(JSON_C_LIBS) $(LDLIBS)

build/swatch-settings: src/settings.cpp src/settings_protocol.h src/settings_json.h Makefile doc/README.md | build/icons/swatch-settings.svg build/icons/swatch-settings.png build/icons/icon.svg build/icons/icon.png
ifdef VIEWER_PC
	$(call check-pc,$(VIEWER_PC) $(filter json-c,$(CORE_PC)))
endif
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -DSWATCH_VERSION='"$(SWATCH_VERSION)"' $(VIEWER_CFLAGS) $(JSON_C_CFLAGS) $(LDFLAGS) -o $@ $< $(VIEWER_LIBS) $(JSON_C_LIBS) $(LDLIBS)

$(DART_SASS) $(LIGHTNING_LIB): build/%: src/vendor/%
	mkdir -p $(@D)
	cp -p $< $@

$(ASSETS) build/autoprefixer/package.json build/autoprefixer/package-lock.json: build/%: src/% Makefile
	mkdir -p $(@D)
	cp -p $< $@

clean:
	$(RM) -r build
