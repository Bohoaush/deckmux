# SDK: folder of the unpacked Blackmagic DeckLink SDK (found in ~/Downloads by default)
# PREFIX: where to install

SDK ?=
PREFIX ?= /usr/local
CXXFLAGS ?= -O3 -g
FLAGS = -std=c++17 -Wall -Wextra -Wno-multichar -fPIC -fvisibility=hidden -pthread -Ibuild/sdk -MMD -MP

COMMON = shm convert driver
LIBRARY = $(COMMON) api device frame stream
PROGRAM = $(COMMON) main card testsource

all: build/libDeckLinkAPI.so build/deckmux

build/libDeckLinkAPI.so: $(LIBRARY:%=build/%.o) src/library.map
	$(CXX) $(CXXFLAGS) -shared -Wl,-soname,libDeckLinkAPI.so -Wl,--version-script=src/library.map -Wl,-z,defs \
		-o $@ $(LIBRARY:%=build/%.o) -pthread -ldl $(LDFLAGS)

build/deckmux: $(PROGRAM:%=build/%.o)
	$(CXX) $(CXXFLAGS) -o $@ $^ -pthread -ldl $(LDFLAGS)

build/%.o: src/%.cpp | build/sdk
	$(CXX) $(CXXFLAGS) $(FLAGS) -c -o $@ $<

# The SDK's path contains spaces, which make cannot handle; use a link instead.
build/sdk:
	@mkdir -p build
	@header=$$(find "$${SDK:-$$HOME/Downloads}" -path '*/Linux/include/DeckLinkAPI_v15_3_1.h' 2>/dev/null | sort | tail -n 1); \
	if [ -z "$$header" ]; then echo "DeckLink SDK 16.0 or newer not found; use: make SDK=/path/to/sdk" >&2; exit 1; fi; \
	ln -sfn "$$(dirname "$$header")" build/sdk

test: all build/client
	tests/run.sh

build/client: tests/client.cpp | build/sdk
	$(CXX) $(CXXFLAGS) -std=c++17 -Wno-multichar -Ibuild/sdk -Isrc -o $@ $< build/sdk/DeckLinkAPIDispatch.cpp -pthread -ldl

install: all
	install -D build/deckmux $(DESTDIR)$(PREFIX)/bin/deckmux
	install -D -m 644 build/libDeckLinkAPI.so $(DESTDIR)$(PREFIX)/lib/deckmux/libDeckLinkAPI.so
	install -D -m 644 etc/deckmux.service $(DESTDIR)/etc/systemd/system/deckmux.service
	$(if $(DESTDIR),,$(MAKE) --no-print-directory enable)

# Make every application see the virtual inputs, not just those under 'deckmux run'.
# The directory takes precedence over the one with Blackmagic's library.
enable:
	echo $(PREFIX)/lib/deckmux > /etc/ld.so.conf.d/000-deckmux.conf
	ldconfig
	@etc/check-driver $(PREFIX)/lib/deckmux/libDeckLinkAPI.so

disable:
	rm -f /etc/ld.so.conf.d/000-deckmux.conf
	ldconfig

uninstall: disable
	rm -rf $(PREFIX)/bin/deckmux $(PREFIX)/lib/deckmux /etc/systemd/system/deckmux.service

clean:
	rm -rf build

-include $(wildcard build/*.d)
.PHONY: all test install enable disable uninstall clean
