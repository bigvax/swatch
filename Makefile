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
VIEWER_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags Qt6Widgets Qt6Svg)
VIEWER_LIBS ?= $(shell $(PKG_CONFIG) --libs Qt6Widgets Qt6Svg)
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
VIEWER_PC = Qt6Widgets Qt6Svg
endif

define check-pc
	@missing="$$($(PKG_CONFIG) --print-errors --exists $(1) 2>&1)" || { \
		printf '%s\n' "$$missing" '' 'Установи пакеты для сборки (Debian/Ubuntu):' \
		'  sudo apt install build-essential pkg-config libjson-c-dev libevent-dev libcurl4-openssl-dev libglib2.0-dev qt6-base-dev qt6-svg-dev' >&2; \
		exit 1; \
	}
endef

SOURCES := src/swatch.c src/history.c src/tray.c src/live.c src/lightning.c src/css_format.c src/build_tasks.c
HEADERS := src/php_log.h src/php_log_watch.h src/history.h src/tray.h src/live.h src/static_site.h src/lightning.h src/lightningcss.h src/css_format.h src/build_tasks.h src/settings_protocol.h src/breeze_desktop.h src/breeze_svg.h
LIGHTNING_LIB := build/lib/liblightningcss_c_bindings.so
DART_SASS := build/dart-sass/sass build/dart-sass/src/dart build/dart-sass/src/sass.snapshot
ICONS := $(patsubst src/%,build/%,$(wildcard src/icons/*.svg src/icons/*.png src/icons/breeze/*/*.svg))
ASSETS := build/projects.json build/swatch.default.json build/autoprefixer/runner.cjs build/autoprefixer/javascript.cjs build/autoprefixer/images.cjs $(ICONS)
ICON_HEADERS := src/breeze_icons.h src/breeze_svg.h
LEGACY_ICONS := build/icons/about.png $(addprefix build/icons/,swatch.png swatch-s.png swatch.argb swatch-s.argb play.png stop.png globe.png log.png ok.png refresh.png configure.png application-exit.png application-exit.svg data-information.png data-error.png)
LEGACY_ICONS += $(addprefix build/icons/,play.svg stop.svg globe.svg log.svg refresh.svg configure.svg exit.svg data-information.svg data-error.svg data-success.svg help-about.svg help-about.png data-help.svg data-help.png)
LEGACY_ICONS += $(wildcard build/icons/16/*.svg build/icons/16/*.png build/icons/settings/*/*.svg build/icons/settings/*/*.png)

.PHONY: all swatch deb tarball clean remove-legacy-icons autoprefixer-runtime linux-autoprefixer-runtime
all: swatch

deb: all linux-autoprefixer-runtime
	./src/package-deb.sh "$(DEB_VERSION)"

tarball: all linux-autoprefixer-runtime
	bash src/package-tar.sh "$(SWATCH_VERSION)"

swatch: build/swatch remove-legacy-icons

autoprefixer-runtime: build/autoprefixer/runner.cjs build/autoprefixer/javascript.cjs build/autoprefixer/images.cjs build/autoprefixer/modules.files

linux-autoprefixer-runtime: autoprefixer-runtime
	@test -n "$(LINUX_NODE)" && test -x "$(LINUX_NODE)/bin/node" && test -r "$(LINUX_NODE)/LICENSE" || \
	    { printf '%s\n' 'Задай LINUX_NODE с путём к распакованному Node.js Linux x64.' >&2; exit 1; }
	install -m 0755 "$(LINUX_NODE)/bin/node" build/autoprefixer/node
	install -m 0644 "$(LINUX_NODE)/LICENSE" build/autoprefixer/Node.js-LICENSE.txt

build/autoprefixer/modules.files: build/autoprefixer/node_modules/.package-lock.json
	cd build && find autoprefixer/node_modules -type f ! -name .package-lock.json | LC_ALL=C sort > autoprefixer/modules.files

build/autoprefixer/node_modules/.package-lock.json: build/autoprefixer/package.json build/autoprefixer/package-lock.json
	$(NPM) --prefix build/autoprefixer ci --omit=dev --include=optional --ignore-scripts --no-audit --no-fund

remove-legacy-icons:
	$(RM) $(LEGACY_ICONS)

build/swatch: $(SOURCES) $(HEADERS) src/lan.h build/lan.o build/breeze_desktop.o $(LIGHTNING_LIB) Makefile doc/README.md | $(DART_SASS) $(ASSETS) build/swatch-log build/swatch-settings
ifdef CORE_PC
	$(call check-pc,$(CORE_PC))
endif
	$(CC) $(CPPFLAGS) -DSWATCH_VERSION='"$(SWATCH_VERSION)"' $(CFLAGS) $(JSON_C_CFLAGS) $(LIVE_CFLAGS) $(TRAY_CFLAGS) -pthread $(LDFLAGS) -o $@ $(SOURCES) build/lan.o build/breeze_desktop.o $(JSON_C_LIBS) $(LIVE_LIBS) $(TRAY_LIBS) -Lbuild/lib -llightningcss_c_bindings -Wl,-rpath,'$$ORIGIN/lib' $(LDLIBS)

build/swatch-log: src/log_viewer.cpp src/php_log.h src/log_file_reader.h src/settings_json.h src/project_log.h $(ICON_HEADERS) Makefile | $(ICONS)
ifdef VIEWER_PC
	$(call check-pc,$(VIEWER_PC) $(filter json-c,$(CORE_PC)))
endif
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(VIEWER_CFLAGS) $(JSON_C_CFLAGS) $(LDFLAGS) -o $@ $< $(VIEWER_LIBS) $(JSON_C_LIBS) $(LDLIBS)

build/breeze_desktop.o: src/breeze_desktop.c src/breeze_desktop.h src/breeze_svg.h Makefile
ifneq ($(filter gio-2.0,$(CORE_PC)),)
	$(call check-pc,$(filter gio-2.0,$(CORE_PC)))
endif
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(TRAY_CFLAGS) -c $< -o $@

build/lan.o: src/lan.c src/lan.h Makefile
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/qrcodegen.o: src/vendor/qrcodegen/qrcodegen.c src/vendor/qrcodegen/qrcodegen.h Makefile
	mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/swatch-settings: src/settings.cpp src/updates.h src/update_schedule.h src/project_template.h src/project_picker.h src/tray_menu.h src/settings_protocol.h src/settings_json.h src/project_log.h $(ICON_HEADERS) src/breeze_desktop.h src/lan.h src/vendor/qrcodegen/qrcodegen.h build/breeze_desktop.o build/lan.o build/qrcodegen.o Makefile doc/README.md | $(ICONS)
ifdef VIEWER_PC
	$(call check-pc,$(VIEWER_PC) $(filter json-c,$(CORE_PC)))
endif
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -DSWATCH_VERSION='"$(SWATCH_VERSION)"' $(VIEWER_CFLAGS) $(JSON_C_CFLAGS) $(TRAY_CFLAGS) $(LDFLAGS) -o $@ $< $(filter %.o,$^) $(VIEWER_LIBS) $(JSON_C_LIBS) $(TRAY_LIBS) -lcurl $(LDLIBS)

$(DART_SASS) $(LIGHTNING_LIB): build/%: src/vendor/%
	mkdir -p $(@D)
	cp -p $< $@

$(ASSETS) build/autoprefixer/package.json build/autoprefixer/package-lock.json: build/%: src/% Makefile
	mkdir -p $(@D)
	cp -p $< $@

clean:
	$(RM) -r build

build/image-dialog: tests/image_dialog.cpp src/settings.cpp src/updates.h src/update_schedule.h src/project_template.h src/project_picker.h src/tray_menu.h build/lan.o build/qrcodegen.o build/breeze_desktop.o
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -O0 -DSWATCH_VERSION='"$(SWATCH_VERSION)"' $(VIEWER_CFLAGS) $(JSON_C_CFLAGS) $(TRAY_CFLAGS) $(LDFLAGS) -o $@ $< $(filter %.o,$^) $(VIEWER_LIBS) $(JSON_C_LIBS) $(TRAY_LIBS) -lcurl $(LDLIBS)

build/log-rotation: tests/log_rotation.cpp src/log_viewer.cpp src/project_log.h src/log_file_reader.h src/settings_json.h | build/swatch-log
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -O0 $(VIEWER_CFLAGS) $(JSON_C_CFLAGS) $(LDFLAGS) -o $@ $< $(VIEWER_LIBS) $(JSON_C_LIBS) $(LDLIBS)

build/project-dialog: tests/project_dialog.cpp src/settings.cpp src/updates.h src/update_schedule.h src/project_template.h src/project_picker.h src/tray_menu.h build/lan.o build/qrcodegen.o build/breeze_desktop.o
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -O0 -DSWATCH_VERSION='"$(SWATCH_VERSION)"' $(VIEWER_CFLAGS) $(JSON_C_CFLAGS) $(TRAY_CFLAGS) $(LDFLAGS) -o $@ $< $(filter %.o,$^) $(VIEWER_LIBS) $(JSON_C_LIBS) $(TRAY_LIBS) -lcurl $(LDLIBS)

build/test-updates: tests/updates.cpp src/updates.h src/update_schedule.h Makefile | build/swatch-settings
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -DSWATCH_VERSION='"$(SWATCH_VERSION)"' $(VIEWER_CFLAGS) $(LDFLAGS) -o $@ $< $(VIEWER_LIBS) -lcurl $(LDLIBS)
